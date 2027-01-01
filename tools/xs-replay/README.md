# Offline Vulkan scene replay

The [Scarlett inline ray query fixture](inline-ray.md) tests live AS builds
and compute ray queries independently of frame replay.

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

## F7 captures during keyboard and mouse play

Build `dlls/gameinput/all dlls/d3d12_xs/all dlls/dxgi/all` in the configured
build tree. The workspace launcher uses the private KBM profile and installs
the capture modules under its lock. See `mod/KEYBOARD_MOUSE.md`.

The player taps F7 with the game focused. GameInput creates one request at
`WINE_GAMEINPUT_CAPTURE` per key-down edge. Set this to the same Windows
path as `XS_DUMP_TRIGGER`, with `XS_DUMP_TARGETS=trigger`,
`XS_CAPTURE_PRESENT_ONLY=1`, `XS_DUMP_DIR` and `XS_CORPUS_DIR`.
The trigger arms the next two PresentX source readbacks. It does not retain
frames from before the key press. The raw images precede the host HUD and
frame generation. For present-only triggers a queue worker waits for the
readback fence and writes the images in submission order. A full queue
holds up to four images and leaves the next request on disk until both
images fit. Each 3840×2160 RGBA8 readback takes about 32 MiB. Once the
copy and file write finish, the queue can retain two tightly packed
readback buffers of up to 64 MiB each for reuse at the same byte size.
`DUMP_BUFFER` reports reuse and allocation time in QPC ticks. The
capture index follows the original frame numbers even if the next press
precedes completion of the previous pair. The HUD reports success after
the files close. Set `XS_CAPTURE_ASYNC=0` for synchronous comparison.
RenderDoc and multi-target dumps keep synchronous readback.
Trigger-only mode keeps indirect batching and normal
resource sweeps available. Recorder timestamps describe command recording,
which can precede execution. Check the event and resource IDs to confirm
coverage. Keep the session private since it can contain GPU memory.

### Native water captures

Use `mod/play-kbm.sh --water` or `KBM_CAPTURE=water` before entering
the world. The regular hardware RT and DLSS-G settings stay in effect.
Tap F7 while looking at the water. Use the printed frame index for
offline analysis. From the workspace root, for the calm dock fixture,

```sh
python3 -B work/wine/tools/xs-replay/water-draw.py --check-chain --max-height 2 "$session/frame-N.json"
```

The test reconstructs the middle 64×64 patch of the coarse simulation
from the 512×512 fine grid, then checks the 158-vertex strips, restart
vertices and shared edges. A CPU rasterizer compares projected clip-space
positions to sampled GPU water coverage and reverse-Z depth. The default
spacing is eight internal pixels. Set `--step 1` for every pixel. The test
omits near-plane crossings and evaluates depth only on covered samples.
It requires 99% coverage and a 99th percentile relative depth error of at
most 1% by default. `--check-chain` requires a grid transfer and the
corresponding pre-simulation, post-simulation, height extraction and water
draw in the same recorded frame. It checks resource identity and exact
contents at four handoffs. Use `--check-grid` for a transfer and a draw
in different frames. Omit both flags to check just the water draw.
The height bound is a scene-specific test threshold. Omit it for
unfamiliar conditions. For single-event tests, pass the
`pass-N-rt-0-0.bin` grid or `pass-N-vertices-0-0.bin` vertex file with
its companion files in the same folder. Run `check-water-draw.py` for
synthetic controls. NumPy is required.

The register liveness regression in `check-vop1-liveness.c` uses the real
decoder and analyzer. Build from the workspace root with a private
scratch directory in `$out` and an idle test prefix in `$WINEPREFIX`.

```sh
make -C work/xs-tools
x86_64-w64-mingw32-gcc -O2 -Wall -Iwork/wine/dlls/d3d12_xs -Iwork/wine-build/include \
  -Iwork/wine/include -Iwork/wine/include/msvcrt -Iwork/wine/libs/zlib \
  -Iwork/wine/libs/vkd3d/include/vulkan -D_UCRT -D__WINESRC__ -DFAR= -DZ_SOLO \
  -D__WINE_PE_BUILD -Wno-packed-not-aligned -mlong-double-64 -mcx16 -mcmodel=small \
  -static -o "$out/vop1.exe" work/wine/tools/xs-replay/check-vop1-liveness.c \
  work/xs-tools/build/shader_gfx10.o work/xs-tools/build/shader_analysis.o -lucrtbase
work/wine-build/wine "$out/vop1.exe"
```

The same build command with `check-mesh-swizzle.c` and `mesh.exe` exercises
mesh wave independence. It covers both DS swizzle modes, a clobbered
allocation sender and actual LDS dependencies for Wave32 and Wave64.

For mesh plane exports, use a fresh scratch directory in `$out`. The
synthetic FSSM cases cover low, high, mixed clip and cull vectors, a
preceding miscellaneous vector, disabled planes, a missing export and a
plane without an enabled source vector. Unwritten distances default to
zero and explicit exports take precedence. Check both direct stores and
the deferred output path with the same input.

```sh
python3 work/wine/tools/xs-replay/check-mesh-distances.py generate "$out/planes"
for dynamic in 0 1; do
    XS_MS_DYNAMIC_OUT=$dynamic work/wine-build/wine work/xs-tools/build/xs_shaderc.exe \
        "Z:$out/planes" "Z:$out/result-$dynamic"
    python3 work/wine/tools/xs-replay/check-mesh-distances.py check "$out/result-$dynamic"
done
```

In mesh and pixel stages flag bit 26 selects matched signature widths on
wide pipelines. The ordinary and batched compilers share this flag. The
mesh shader can omit a duplicate parameter for a clip plane only after
checking that no pixel input uses the location. The plane itself stays
in the per-vertex built-in block, including in depth-only pipelines.

* `XS_CAPTURE_PASSES` selects comma-separated eight-digit hex stage tags
  for the native recorder. The launcher supplies the observed simulation,
  patch generation and rasterization tags. For other scenes match tags to
  the captured PSO and shader hashes before drawing conclusions.
  `XS_CAPTURE_VERTICES` selects vertex or mesh stages to instrument. Those modules
  bypass the shader cache and are saved as `corpus/probe-KEY.spv`.
  `XS_CAPTURE_WATCH=256x256:2` logs matching texture bindings by size and
  DXGI format during a capture.
* `XS_CAPTURE_ARGS` accepts the same stage tags for argument-only F7
  readbacks on native indirect and converted domain calls. A matching
  full pass takes precedence. The recorder skips direct draws and avoids
  copying attachments and descriptor tables for argument-only events.
  Selected calls can split merged work and add GPU barriers during F7.
  The ordinary submission fence still gates publication. Inspect
  `passes[].copies[]` entries with role `args` for the buffer offset and
  `words` (little-endian unsigned 32-bit values for copies up to 32 bytes).
  Longer records remain in the binary payload. `arguments` on the event
  describes the signature kind, maximum count and stride. The argument
  buffer alone does not establish how many records a count buffer allowed
  or whether a predicated call executed. A hang can prevent publication.
* To inspect a tessellation domain dispatch, set both `XS_CAPTURE_PASSES`
  and `XS_CAPTURE_VERTICES` to its mesh tag. The `domain` event contains
  the converted arguments consumed by ExecuteIndirect. Mesh export mode
  omits attachment and descriptor copies to conserve the frame budget.
  The `mesh` payload starts with two little-endian uint32 values for enable
  and attempted record count. Up to 65,536 records follow. Each has eight
  uint32 words. The first is the local invocation with bit 31 set for a
  primitive, then group X, Y, Z and either the four clip-space float bits
  or three indices and the packed export word. Record order is unspecified.
  Selected mesh draws stay separate during capture so each export stream
  has its own argument record. Other frames can still merge those draws.
  Run `python3 mesh-exports.py /path/to/capture/pass-*-mesh-0-0.bin`
  for single-record dispatches. The check rejects truncated streams,
  ambiguous duplicates and triangles with missing or nonfinite positions.
  Coincident points can be intentional and are counted separately.
* `passes` in the frame JSON includes recording frame, event, pipeline ID,
  shader tags, operation, arguments, root user data, recorded copies,
  unbound slots and incomplete reads. Each `pass-*.bin` has one JSON
  header line and the binary payload. Respect pitch and format. The
  command stream copies selected inputs before use, and UAVs, render
  targets, depth and optional positions after use. The normal submission
  fence gates publication. For a repeatedly submitted list, only the
  first publication is retained. The capture window can straddle frames.
* Limits per armed present are 512 requests, 32 MiB per copy and 256 MiB
  total, with up to 1,048,576 vertex invocations per draw. Textures cover
  subresource zero of single-sample 2D resources. The recorder covers
  ordinary draws, dispatches and the native indirect path. It cannot
  reconstruct an arbitrary GPU frame. Check for missing events, late
  readbacks and overflows. Copy barriers and instrumentation affect timing.

### Optional RenderDoc recording

The launcher’s `--replay` mode also loads the matching local RenderDoc
Vulkan layer from startup. `XS_CAPTURE_LAYER` names its already loaded
library. At the two boundaries of the first frame, Wine waits for both
the queue fence and DXGI worker submission. A native worker calls the
public RenderDoc app API. The launcher uses a per-run directory for
`RENDERDOC_TEMP` and `RENDERDOC_CAPFILE`. Captures may stall for minutes
and consume tens of GiB. Keep captures private, as they contain GPU memory.

Each session contains the following evidence.

* `title.log` links to the original log. `modules.sha256` records the build.
* `frame-N.log` includes the request, pipeline observations, available skip
  reasons and capture status. `frame-N.json` indexes both PNGs, guest
  bindings and shader candidates. Tag matches alone do not prove identity.
* `corpus/bindings.jsonl` maps captured pipeline IDs to original stage SHA-256
  hashes and root signature hashes, including uncompiled inputs where
  present. Loading workers prepare mappings for F7 before the first shot.
  Use the IDs in that frame's `CAPTURE_PSO` records to identify observed
  bindings. A mapping by itself does not establish that a draw ran.
  Use `blobs/`, `rs/`, `state/`, `used-pso.jsonl` and `manifest.jsonl`
  under `corpus/` for offline compilation. `spv/` holds available matching
  cached modules. A missing cache entry does not prove a missing shader.
  New manifests and F7 shader candidates include a `variant` object. Its
  `kind` is `ordinary`, `compute_batch` or `mesh_batch`. Batched variants
  include the record layout used to translate the stage. A mesh batch
  can include a pixel shader. When a batch bypasses the shared cache,
  Wine saves the compiled module as `corpus/probe-KEY.spv`. F7 and
  `xs-fault-report.py --manifest` prefer that file over a disk entry
  with the same key. The report keeps the logical cache name and records
  the session filename in `captured`. Older rows without a variant have unknown
  layout. Match the cache file in the queue report to distinguish variants
  with identical guest inputs. A candidate alone cannot establish execution.
* `scene.json` lists completed Vulkan captures. An app-controlled capture can
  report UINT32_MAX as its RenderDoc frame. Only for these single-frame
  entries the runner accepts the separately recorded `xs_present` number.

Run `python3 -B tools/xs-replay/capture-index.py "$session" --shader-dir "$cache"`
to rebuild indexes after an interruption. The launcher passes the active
shader cache automatically. To recover missing modules in existing indexes
without rebuilding them, add `--repair-spv` after the session finishes.
Use the cache from that run, usually `runtime/kbm-play/rt-sc` with hardware RT.
From the workspace root, use `mod/replay-kbm.sh "$session/frame-N_capture.rdc" --repeat 3`
after the game exits. Compare the resulting PNG against the live frame,
allowing for the HUD and scaling. Check the original log for held queues
and device errors. See the RenderDoc section for shader replacement syntax.
Only recorded GPU work can be replayed. A skipped draw, missing upload or
CPU-side fix can still require another live run.

Use `check-capture-index.py` to test indexing, `mod/play-kbm.sh --test` for
key edges, and `xs-present-parity.exe --capture` with the above environment
on the software Vulkan fixture. Expect captures at frames 3 and 6 and
source readbacks in red, green, green, red order.
Repeat in an empty output directory with `--capture-gated` and
`XS_MAX_INFLIGHT=0 XS_DIRECT_PRESENT=0` on the software fixture.
The first present of each pair must return while a host fence blocks
execution. Its raw file must be absent until the gate opens. Compare
all four files byte for byte with the synchronous control.

## Device loss reports

Set `VKD3D_REPORT_FAULT=1` before device creation to request
`VK_EXT_device_fault` where available. Combine it with
`VKD3D_QUEUE_CHECKPOINTS=2` for nearby commands. Both diagnostics are
opt-in in Wine. The `FAULT_READY` line shows which facilities were enabled.
On confirmed device loss, one thread per device asks the driver for the
description, up to 64 addresses and eight vendor records. An empty address
list is valid. The driver can also return partial data. No vendor binary
or full shader dump is requested.

For read and write faults, `VKFAULT_NATIVE` compares the entire address
precision range against registered native buffer addresses and the last
4,096 unregistrations. `VKFAULT_BUFFER` gives up to eight matches per class,
newest first for retired buffers. The default synthetic VA space, guest
aliases, images and unregistered allocations are outside this lookup.
The live registry and retired ring describe the time of the query. A hit
can reflect address reuse. A resource pointer is only a numerical identifier.

Set `VKD3D_REPORT_BINDINGS=1` alongside `VKD3D_REPORT_FAULT=1` to match
driver addresses even with synthetic D3D12 VAs. This requires
`VK_EXT_debug_utils` and `VK_EXT_device_address_binding_report`.
Check `FAULT_READY bindings=1`. The instance keeps up to 262,144 active
ranges and the last 65,536 unbinds, using about 29 MiB and a callback per
driver binding event. Use this for diagnosis and measure its CPU cost.
Each `VKFAULT_BINDINGS` line reports coverage and hit counts over the
driver's address precision interval. `dropped` counts live pool overflows
and `unmatched` counts unbinds without an exact recorded bind.
`VKFAULT_BINDING` lists up to eight hits per state, including object type,
handle, range, flags and uptime in milliseconds. Handle zero means the
event lacked a single object. An unbind with no observed bind has
`bind_ms=0`. For D3D12 resources, `annotated` and `missing` count successful
and unsuccessful joins by Vulkan handle at bind time. If the driver reports
an entire heap, the lookup uses the bound resource offset and Vulkan memory
requirement size. `outside` counts excluded neighbours. The history covers
the instance and may include other devices.
Use timestamps to check reuse. Neither a hit nor an empty result establishes
which descriptor a shader read.
The JSON `addresses` section joins each fault with binding coverage, matching
objects and the separate native registry. With Vulkan validation, handle
wrapping can prevent resource joins. For this check only, use
`VK_LAYER_DISABLES=VK_VALIDATION_FEATURE_DISABLE_UNIQUE_HANDLES_EXT`
and verify the `annotated` and `missing` counts.

`CHECKPOINT_NEAR` records up to three neighbouring commands on each side
of a tracked operation, or up to four commands at the indicated list edge.
These records come from the same recording ID. They indicate recorded
order only. The driver marker remains separate, including after a replay.
The extra search runs only after device loss.

Save one process per log. The following offline command writes a report
with the first error of each kind, the surrounding present and frame
generation counters, fault data, queue positions and cache matches.

```sh
python3 tools/xs-replay/xs-fault-report.py run.log --shader-dir /path/to/run-cache \
    --manifest /path/to/run/corpus/manifest.jsonl --output run.fault.json
```

The optional `--manifest` joins cache names to the same run's guest inputs
in `shader_corpus.by_cache_file`. Each record names the shader blob SHA-256,
stage, output mask and root signature. Cache aliases remain separate. Use
the corresponding `corpus/blobs/` and `corpus/rs/` files for offline tests.
With `--output`, the terminal also prints the device loss summary, including
only Xids with a matching PID. Without it, stdout remains JSON.

The report keeps the last 16 explicit queue fence timeouts and the eight
longest individual 3D frame intervals of at least 250 ms in
`queue_fence_timeouts` and `long_frames.longest`. A timeout on its own
does not establish device loss. The frame number at a wait is the latest
heartbeat or timing record seen so far. A heartbeat can precede the wait.
Each fence wait's `followup` records the first higher `PRESENT_HB` or
`FRAME_T` number or an intervening Wine console exit, whichever comes
first. A timing line for the same frame can follow a failed wait. When
both records identify a Wine process, only matching IDs count.
`elapsed_ms` measures time between the two Wine log timestamps when both
are available and ordered. It cannot measure GPU execution time. A null
followup means the starting frame or a subsequent event is missing.

For long frames, `next_frame` is the next higher single-frame timing record
observed in the log. It shows CPU progress and cannot verify that an image reached the
display. `dump_logged` identifies matching frame dump records.
`timings_ms` contains available counters that can overlap across threads
or include one another. Keep them separate. Sampled draw and staging
estimates are omitted. All of this analysis runs after exit.

On Linux add `--journal --pid PID --start START --end END` with Unix
seconds from the current boot to correlate kernel events. Xids without a
PID are marked as time-only evidence. The report also accepts `--exit-code N`.
Keep the source log, matching binaries and cache. If a log ends during
a report the decoded window can be incomplete.

If the title handled the exception and wrote a dump, add
`--minidump /path/to/matching.dmp`. Check the dump timestamp against the
run, particularly when a prefix contains several sessions. The `minidump`
section gives the Wine thread ID, exception code, instruction address and
module offset when known. Memory faults also give the operation and target
when recorded. A null location means the dump listed no image there.
On AMD64 the first 4 KiB from the saved exception stack pointer can supply
up to 16 `stack_candidates`. These pointers can include data or stale
values. They do not prove a call chain or ownership of the fault.

If Wine logs its default console handler entering process shutdown before
an unhandled SEH exception on the same Wine thread, the first exception
includes `preceding_console_exit`. This records the log line, Wine thread
prefix, hexadecimal Wine process ID, console event and last frame observed
before shutdown. The exception stays in the report. Check earlier GPU waits
and kernel events separately when diagnosing a freeze.

A Wine critical-section timeout appears as `critical_section_timeout`.
The report keeps the last 32 observations in `critical_section_waits`.
Each names the section, waiting and owning Wine thread IDs in hex,
the next retry interval and the surrounding frame numbers. Repeated
observations can describe the same wait. A later frame shows that
presentation advanced. The log alone cannot prove a deadlock or identify
what the owning thread was doing.

### Memory pressure

With `trace+vkmemory` in WINEDEBUG, win32u samples process-wide allocations
and frees at Vulkan memory and present calls about every two seconds.
The counters cover successful explicit allocation requests. Imported
memory can alias other allocations. Driver-private memory and actual
residency cannot be inferred by adding up these counters.

On Linux the launcher can run `xs-fault-report.py run.log --monitor UNIT.scope`
outside the title scope after writing `XS_RUN scope=UNIT.scope` and
`XS_RUN pid=PID` to the log. It writes `run.memory.jsonl` until the process
leaves the scope. Run the normal report after exit. It compares observed
peaks and changes since the first sample after two minutes, falling back
to the start on shorter runs. Data sizes use bytes. The cgroup's shmem is
included in file, and process RSS can count aliases multiple times.
When available, the journal supplies the matching cgroup's OOM snapshot.

The same monitor checks new log bytes every two seconds. On the first
explicit queue fence failure, Vulkan timeout report or device loss report,
it tries to write `run.stall.jsonl` while the title is still in the scope.
No GPU call, debugger attach or F7 request is involved. A fast exit can
leave fewer than two observations. The post-exit report still runs.
A long frame or a pause alone does not trigger a sample.

The monitor keeps four scope pressure readings in memory at the same
two-second cadence until it detects a wait. In `run.stall.jsonl` and
`run.live.json`, `event.pressure_intervals` covers up to three intervals.
Each interval has monotonic `start` and `end` times in seconds and changes in
`delta_us` for CPU, memory and I/O pressure. Missing and reset counters
are omitted. The last interval can include time after the wait was logged.
These are scope-wide observations around detection. They can show
contention during a freeze without identifying which thread or GPU command
caused it.

Each line includes the event's byte offset in the log, the most recent
frame message within 256 KiB if available, the matching memory sample
time, cumulative CPU, memory and I/O pressure totals for the scope in
microseconds, and thread data from Linux procfs. Compare the two samples
about 250 ms apart by Linux TID and `start_ticks`. Where available,
`cpu_ns` and `runqueue_ns` are cumulative counters. The kernel wait
channel is sampled separately from the thread state and may be hidden.
These observations can show a runnable thread consuming CPU during a
wait. They cannot establish which shader the GPU was executing.

If the title stays in scope for two more polls (about four seconds), the
monitor writes a preliminary `run.live.json` once. It reads at most 8 MiB
of log records starting up to 256 KiB before the event. The report includes
recent scope samples with observed log sizes, the queue summary, and only
Xids attributed to this PID in the last minute since attachment. Check
`warnings` for journal access errors. A later kernel event or a partial
queue dump may only appear in the final report.

`log_begin` and `log_end` bound the complete records in bytes, excluding
the end offset. `capped` flags a longer log. `partial_line` flags an
incomplete last line in the window. `next_logged_frame` requires a larger
frame number after the wait. The same frame can log its timing even when
the wait times out. A larger number alone cannot confirm GPU completion.

The report also preserves recent upload and texture pool counters. Each
`UPLOAD_SLAB` heap holds 32 one-MiB pages. Available pages include unused
space in partially occupied heaps. `UPLOAD_LARGE` tracks dedicated bytes
separately. Subtract freed from allocated to include both active and idle
dedicated pages.
When the title exits before the monitor, `scope_memory.last_resident`
preserves the last sample with process RSS. `last_pool_growth` gives the
most recent logged expansion per pool, including textures (0) and buffers
(1). These sparse snapshots can predate the final live allocation counts.

For a bounded Wayland pacing capture, add `WAYLAND_DEBUG=client` to an
`XS_DLSSG=1` launch and run `python3 tools/xs-replay/xs-frame-pacing.py run.log`.
The tool measures intervals within successful FG-on periods for the surface
with the most buffer attachments. It uses compositor timestamps for displayed
frames. A null result means insufficient observations. Buffer attachments and
Streamline counts alone cannot establish what reached the display.
The `_45_55` fields select non-overlapping windows of 50 intervals averaging
45–55 FPS within each stream, retaining both short and long intervals.
The default synchronized path preserves generated frames in FIFO order.
`XS_PRESENT_SYNC=0` selects the unsynchronized comparison path.

## Queue checkpoints after a GPU stall

Set `VKD3D_QUEUE_CHECKPOINTS=1` on a device with
`VK_NV_device_diagnostic_checkpoints`. Leave `XS_CHECKPOINTS` unset.
The latter selects the older per-operation markers and changes XS batching.
The queue mode adds two driver markers per host command list recording and
keeps the most recent 1,024 attempted list executions per physical queue.
This costs recording time, driver tracking and a short history lock per
batch. Use an uninstrumented control for performance measurements.

Collect vkd3d error output from one process. Run
`python3 tools/xs-replay/resolve-queue-checkpoints.py run.log` for JSON lines.
The timeline wait watchdog can report CPU history after 15 seconds. Only
confirmed Vulkan device loss permits a driver query. Each stage reports a
recording boundary. The odd marker is the end and the preceding even marker
is the beginning. An attempted batch can fail to submit. Replays share a
recording ID and a reset can reuse the host list pointer. Check the retained
matches, eviction count and window completeness before attributing work.
A stage marker alone cannot identify a faulting instruction or prove that
the entire list completed.

Use `--batch-order` to compare recurring submission patterns across runs.
For a unique match in a complete queue window, `batch_order.ranks` lists
the ranks of the recording IDs in submission order, starting at zero for
the smallest ID in the batch. For example, IDs 90, 12, 50 give [2, 0, 1].
`matching_count` counts batches in the same window with exactly these
ranks, including the marked batch. The nested `previous` and `following`
fields give the nearest matching batch IDs. Compare the queue, stage, boundary,
zero-based list index and ranks across logs. The resolver omits the field
for incomplete batches or repeated IDs within the batch. Ranks describe
the order of ID allocation subject to counter wrap. A matching pattern
does not establish the contents of a recording or identify a shader.

On a 64-bit build, set `VKD3D_QUEUE_CHECKPOINTS=2` to bracket Vulkan draws,
dispatches, copies, resolves, fills and attachment clears within those same
recordings. Leave `XS_CHECKPOINTS` unset. This preserves batching, including
indirect draws, and adds two markers per tracked command. It adds a device
lock during recording, driver overhead and a bounded metadata ring. Use it
for fault isolation and keep it out of performance comparisons. An unsupported
extension disables queue checkpoints. Failure to allocate the ring or a
32-bit host falls back to list boundaries.

For longer runs, combine `VKD3D_QUEUE_CHECKPOINTS=2` with
`VKD3D_CHECKPOINT_STRIDE=16`. The CPU still records each operation. The
GPU receives one marker after each group of 16 operations, plus the two
list boundaries. Values from 2 through 32 select a group size. The default,
1, keeps both markers per command. Invalid values fall back to 1.

The resolver reports `checkpoint_stride` for grouped runs. A stage can
stop anywhere before the next marker. Where the recording is known,
`following_group` gives the inclusive ordinal range after the marker and
the number of records still present in `nearby`. Check `complete` before
using this range. A list-end marker has no following group. A stage marker
alone cannot identify a faulting instruction or prove a shader caused a loss.

On confirmed loss the backend also walks the submission interval between
the bottom and top markers on each queue. Both recordings must have unique
positions in the retained queue history. `QUEUE_SPAN` records the inclusive
command bounds per list, including any partial groups on the ends.
`QUEUE_WORK` carries matching operation details in submission order. The
optional `recorder` field identifies the backend function that recorded a
command. This distinguishes internal UAV clears, buffer uploads and guest
dispatches even when their workgroup counts match. Older logs lack this
field. Only tracked operations are covered. An empty interval has
`first == last + 1`.
The additional dump is capped per queue at 4,096 commands and 64 nonempty
list scans. The resolver attaches `pending_span` to the bottom marker,
with `complete` false for missing command records or a clipped interval.
On a complete span with matching marker bounds, `between_markers` counts
commands recorded between the two markers. The final `after_top` commands
follow the top marker and remain in the same list. This can be a whole
group, a short tail, or one command following its begin marker. Neither
count establishes execution or completion of an individual command.
The dump can be absent on ambiguous resubmissions, incomplete history or
allocation failure.

On timeout, Vulkan may still consider the device healthy. Wine keeps the
last observed retirement timeline value separate from the attempted batch
number. `QUEUE_PENDING` identifies the retained attempts past that value.
`timeout_span` covers up to 8,192 operations from 256 nonempty lists per
queue. Its `complete` field refers to coverage of the CPU history. Completed
GPU work can still be present, since the cached value can lag the hardware.
No NV marker query is issued on a timeout. A fence worker checks for a
confirmed device loss on a separate semaphore counter query before retrying.

At level 2, once the CPU dump for a physical queue is complete, the next
timed-out timeline fence worker on that queue can sample its retirement
semaphore once. The watchdog itself does not call the driver. This adds
no Vulkan calls on successful waits. The optional `QUEUE_RECHECK` result
appears in `timeout_span.recheck`. A successful reading gives a later
`completed` value and the `first_remaining` recorded batch beyond it, or
null if the entire recorded window is covered. This is a later observation,
not the GPU position at the original stall. The original commands remain
available. Missing or ambiguous history can prevent this mapping. A failed
query supplies only its Vulkan result. Device loss follows the usual fault
path. A worker stuck inside the driver or a wait that recovers before the
sample may leave only the original CPU dump.

The `--probe-async` fixture requests the XS auxiliary direct queue and
checks the single-queue fallback and a distinct second backend queue.
It forwards both to one real software-driver queue. The retirement
observation must follow the physical queue selected before first submit.
This checks the fence worker's bookkeeping without relying on concurrent
hardware execution.

For large timeout reports, build the optional host helper once from the
Wine source tree. Set `build` to the absolute Wine build directory. The
KBM launcher uses this location automatically. Without the helper the
resolver uses the Python implementation of the same fingerprint.

```sh
mkdir -p "$build/tools/xs-replay"
export XS_CHECKPOINT_HASH_LIB="$build/tools/xs-replay/checkpoint-hash.so"
cc -O3 -fPIC -shared tools/xs-replay/checkpoint-hash.c -o "$XS_CHECKPOINT_HASH_LIB"
```

Run `python3 tools/xs-replay/resolve-queue-checkpoints.py run.log --shader-dir /path/to/run-cache`
after the run. The optional lookup compares byte count and 64-bit FNV-1a
of each submitted stage with the top-level `*.spv` files. It lists all
matching filenames and their SHA-256 digests. A missing file, specialization,
or a pipeline created from other bytecode can leave the list empty. The
fingerprints cover CS or the primary MS/VS and PS, without root state,
other stages or specialization data. Internal Vulkan work can have no
application stage attached.

The `operation` field identifies the one-based tracked command within the
recording. Its `boundary` describes the driver marker immediately before or
after that command. Each recording publishes blocks of 32 command details
and publishes the remaining commands at Close, before submission. This
does not change GPU marker placement. The device retains the most recent
131,072 published commands, including those from lists closed out of order.
An evicted entry retains its recording and ordinal. Ordinals saturate at
8,388,607 with `detail=overflow`. Commands such as barriers between markers
are outside this count. The three logged arguments have these meanings.

| Vulkan work | Arguments |
| --- | --- |
| Direct dispatch or mesh tasks | X, Y, Z group counts |
| Direct draw | Vertex or index count, instance count, first vertex or index |
| Indirect draw or mesh tasks | Argument byte offset, maximum count, stride |
| Indirect dispatch | Effective argument byte offset, 1, 0 for each submitted record |
| Single buffer copy | Source offset, destination offset, bytes |
| Batched or image copy and resolve | Region count, 0, 0 |
| Indirect memory copy | Address, count, stride |
| Query result copy | First query, count, destination offset |
| Fill or attachment clear | Offset, bytes, value or attachment count, rectangle count, 0 |

Build the software fixture with a configured Wine build and Wine source
tree. Run it under a disposable Wine prefix with the matching wined3d,
Vulkan validation and a CPU Vulkan implementation with one queue family.
It injects the NV extension, an optional second queue and synthetic submit
failures in process. The CPU driver sees the successful submissions only.

`--view-loss` injects `VK_ERROR_TOO_MANY_OBJECTS` during a graphics root SRV
replacement and a compute root UAV replacement. It checks that Close fails,
submitting a batch containing the invalid list removes the device before any
Vulkan submit, and both fence waiters wake. The buffer view errors in this
test are expected.

The companion `enhanced-barriers.c` records barriers on a direct list and
checks the Vulkan stage and access masks before forwarding each call. It
closes the list without submitting it. Run the indirect modes in separate
processes and enable Vulkan validation. Both clamping and domain mesh
conversion read guest arguments in compute. The tests check the producer
and reuse barriers and keep the internal scratch fetch limited to indirect
execution. On a device with acceleration
structures, set `XS_HW_RT=1` to cover the native build and copy stages.
The `build-to-query` line then shows `2000000->800`. A device without this
extension must retain the conservative `10000->800` path.

```sh
x86_64-w64-mingw32-gcc -O2 -D_UCRT -D__WINESRC__ -D__WINE_PE_BUILD \
    -I"$build/include" -I"$src/include" -I"$src/include/msvcrt" \
    -I"$src/libs/vkd3d/include" -I"$src/libs/vkd3d/include/vulkan" \
    -o enhanced-barriers.exe "$src/tools/xs-replay/enhanced-barriers.c" -lucrt -luuid
VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation XS_INDIRECT_CLAMP=0 XS_TESS_MESH_1D=0 "$build/wine" enhanced-barriers.exe
VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation XS_INDIRECT_CLAMP=1 XS_TESS_MESH_1D=0 "$build/wine" enhanced-barriers.exe --clamp
VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation XS_INDIRECT_CLAMP=0 XS_TESS_MESH_1D=1 "$build/wine" enhanced-barriers.exe --domain
```

To include the XS command list entry points, add `-DTEST_XS_BARRIERS`
and `-I"$src/dlls/d3d12_xs" -I"$src/libs/zlib"` to that compile command.
Use the matching XS DLL and `WINE_GAMEOS=1`. Run the domain case with
`XS_DEFER_BARRIERS=1` and `0`. Both should report one dependency in
`xs-legacy-to-indirect`. The `xs-global-read-indirect`,
`xs-buffer-read-indirect` and `xs-legacy-read-indirect` checks each expect
one dependency as well. They cover the second step of a write made visible
first to a shader and then to an indirect command. The backend checks also cover a copy
reader and a merged indirect read and copy destination.
With deferral off, `xs-uav-pairs` should report
three barriers, or four with `XS_BARRIER_COALESCE=0`. The last dependency
must always run from compute to fragment shading.

```sh
x86_64-w64-mingw32-gcc -O2 -D_UCRT -D__WINESRC__ -D__WINE_PE_BUILD \
    -I"$build/include" -I"$src/include" -I"$src/include/msvcrt" \
    -I"$src/libs/vkd3d/include" -I"$src/libs/vkd3d/include/vulkan" \
    -o queue-checkpoints.exe "$src/tools/xs-replay/queue-checkpoints.c" -lucrt -luuid \
    "$build/dlls/ntdll/x86_64-windows/libntdll.a"
unset XS_CHECKPOINTS VKD3D_QUEUE_CHECKPOINTS
"$build/wine" queue-checkpoints.exe
VKD3D_DISABLE_EXTENSIONS=VK_EXT_shader_subgroup_vote "$build/wine" queue-checkpoints.exe
VKD3D_DISABLE_EXTENSIONS=VK_EXT_shader_subgroup_ballot "$build/wine" queue-checkpoints.exe
"$build/wine" queue-checkpoints.exe --wait-loss
"$build/wine" queue-checkpoints.exe --view-loss
"$build/wine" queue-checkpoints.exe --retire-order
export VKD3D_QUEUE_CHECKPOINTS=1
"$build/wine" queue-checkpoints.exe --enabled
"$build/wine" queue-checkpoints.exe --wrap
"$build/wine" queue-checkpoints.exe --unsupported
XS_CHECKPOINTS=1 "$build/wine" queue-checkpoints.exe --ops
export VKD3D_QUEUE_CHECKPOINTS=2
"$build/wine" queue-checkpoints.exe --probe-loss
"$build/wine" queue-checkpoints.exe --probe-retire >retire.log 2>&1
"$build/wine" queue-checkpoints.exe --probe-async >async.log 2>&1
"$build/wine" queue-checkpoints.exe --work >work.log 2>&1
"$build/wine" queue-checkpoints.exe --evict >evict.log 2>&1
python3 "$src/tools/xs-replay/check-work-checkpoints.py" work.log evict.log
VKD3D_CHECKPOINT_STRIDE=16 "$build/wine" queue-checkpoints.exe --group >group.log 2>&1
VKD3D_CHECKPOINT_STRIDE=16 "$build/wine" queue-checkpoints.exe --group-short >short.log 2>&1
VKD3D_CHECKPOINT_STRIDE=16 "$build/wine" queue-checkpoints.exe --group-evict >group-evict.log 2>&1
VKD3D_CHECKPOINT_STRIDE=32 "$build/wine" queue-checkpoints.exe --span >span.log 2>&1
VKD3D_CHECKPOINT_STRIDE=32 "$build/wine" queue-checkpoints.exe --span-evict >span-evict.log 2>&1
python3 "$src/tools/xs-replay/check-work-checkpoints.py" work.log evict.log \
    --group group.log short.log group-evict.log --span span.log span-evict.log \
    --retire retire.log --async-retire async.log
```

The default test injects device loss on a submission without an attached
signal. With timeline semaphores, `--wait-loss` instead injects loss in the
fence worker after a successful software wait. Both check that pending and
new waits on unrelated fences wake and that the device reports removal.
The watchdog probes before the failure must leave the device healthy.
With `--probe-loss`, the first injected timeout recovers. The second
returns device loss through the counter query and must wake blocked waiters.
The probe modes also exercise the Scarlett timed fence helper. One waiter
remains armed while 64 shorter waits expire on the same fence. Signalling
their thresholds must invoke no cancelled callbacks. The final signal must
wake exactly the remaining waiter. Check the polling fallback. Both a wait
already armed at device removal and one started afterwards must report
failure even when the fence reads UINT64_MAX.

The test also compares the subgroup vote and ballot features reported by
CheckFeatureSupport with the extension list passed to vkCreateDevice. Run
each disabled-extension case in a fresh process. The experimental
`XS_SPV_KHR_BALLOT=1` path uses SPV_KHR_shader_ballot only for compute
shaders on a device with the ballot extension enabled. It uses a distinct
shader cache key. Other stages and unsupported devices keep core ballots.

The `--retire-order` case uses three logical DIRECT queues on a single
Vulkan queue with timeline semaphores. Two wait on a gate. The third
continues submitting while the test tracks destruction of two unused
buffers released after the blocked executes. The expected destruction
masks are `0 1 3` when the older execute is released first and `0 0 3`
when the newer execute is released first. This case passes through
the driver's queue selection and simulates no device loss.

Run `xs-present-parity.exe --removed` on the same isolated software stack
with `XS_LINEAR_READBACK=0` and `1`. The test removes the host device through
ID3D12Device5. The guest fence must wake with UINT64_MAX, its GetGpuAddressX()
word must poison to UINT64_MAX to wake CPU mwaitx pollers, and PresentX must
report device removal.

In the enabled run expect two timeout reports and two loss reports. The
first loss has one direct match. The second has an ambiguous direct queue
replay and an unresolved null async marker.
With `--wrap`, each direct loss report retains 1,023 matching attempts and
the first attempt of the new recording. Both synthetic devices must pass.
The command tests use a real compute pipeline, two direct dispatches and
two indirect records at offsets 8 and 24. They exercise reset, release,
replay, eviction and cache aliases. The eviction case intercepts additional
dispatches before they reach the CPU driver.

For the simulated address queries use the same isolated software stack,
a 64-bit build and a CPU driver with buffer device addresses. The first
case exercises live and retired native addresses, partial vendor data and
list-edge markers. The second has no checkpoints and no fault addresses.

```sh
unset XS_CHECKPOINTS
export VKD3D_REPORT_FAULT=1 VKD3D_QUEUE_CHECKPOINTS=2
WINE_D3D12_CUDA_INTEROP=probe "$build/wine" queue-checkpoints.exe --fault >fault.log 2>&1
"$build/wine" queue-checkpoints.exe --fault-only >fault-only.log 2>&1
export VKD3D_REPORT_BINDINGS=1 WINE_D3D12_CUDA_INTEROP=probe
"$build/wine" queue-checkpoints.exe --bindings >bindings.log 2>&1
"$build/wine" queue-checkpoints.exe --bindings-unsupported >unsupported.log 2>&1
python3 "$src/tools/xs-replay/check-work-checkpoints.py" work.log evict.log \
    --fault fault.log --fault-only fault-only.log \
    --bindings bindings.log --bindings-unsupported unsupported.log
```

## Single-sample quad coverage

`XS_DYNAMIC_QUAD_MASK=1` shares a masked pipeline across partial coverage
patterns. It requires the matching wined3d backend. Both sides must agree on
a private word in the host push constants. Prefer padding in an aligned row.
When all rows are full, only the masked pipeline uses a larger layout. Other
layouts and older backends keep the literal variants. A zero mask culls the
draw, and full coverage uses the ordinary pipeline. The used-pipeline index
can now preload a previously seen dynamic variant. A newly encountered variant
still uses the ordinary pipeline until asynchronous compilation completes.

Use the matching private header to build the fixture. The vertex shader draws
a full-screen triangle. A synthetic Scarlett pixel shader reads a guest root
constant. The fixture checks all 16 masks in direct and indirect draws, the
number of variants, and whether the original layout was retained.

```sh
glslangValidator -V tools/xs-replay/xs-quad-mask.vert -o "$scene/quad.spv"
x86_64-w64-mingw32-gcc -O2 -Wall -I dlls/d3d12_xs -I "$wine_build/include" \
    -I include -I libs/vkd3d/include -I libs/vkd3d/include/vulkan \
    -o "$scene/xs-quad-mask.exe" tools/xs-replay/xs-quad-mask.c
for enabled in 0 1; do
    for layout in "" --tables --full; do
        env -u DISPLAY WINE_GAMEOS=1 WINEPREFIX="$test_prefix" XS_DYNAMIC_QUAD_MASK="$enabled" \
            "$wine_build/wine" "$scene/xs-quad-mask.exe" "$scene/quad.spv" "$enabled" $layout || exit 1
    done
done
```

For a diagnostic run, set `XS_VARIANT_TRACE=1` and enable `warn+d3d12_xs`.
Run `python3 tools/xs-replay/quad-variants.py run.log` to count creations and
completions. Encoding 15 denotes dynamic coverage. Parent fingerprints are
preload hints and may group different pipelines. Worker durations overlap,
and the trace includes speculative preloads. Measure frame times separately.

The `mesh` summary includes ordinary and masked jobs, grouped by the phase at
completion. With `+timestamp`, `estimated_pair_overlap_ms` reports worker
milliseconds beyond the union of host compile intervals for each mesh and
pixel shader pair. It estimates each start from the logged completion and
host duration. Records without a leading timestamp count toward total work
and appear separately as untimed jobs. Only timed jobs contribute to overlap.
Compare runs with the same cache inputs, job counts and
failure counts. Distinct pipeline states can share a pair. The scheduler
keeps their builds separate and lets the first worker warm the driver cache.

## Counted mesh draws

Use `XS_INDIRECT_CLAMP=2 XS_EI_MERGE=1` for counted mesh draws. The merge
switch implies `XS_EI_BATCH=1`. The clamp supplies the argument table and
is disabled by default. Value 2 selects mesh draws only. For supported
mesh pipelines, consecutive single-record
indirect draws can share a host call while retaining their root constants,
descriptor table bases, and raw root SRV views. The host command reads the
count and draw records from upload pages retained by the command allocator.
The host backend publishes all views for a batch together at the next mesh
bind or when closing the list. Draws with different root offsets can share
a whole-resource view where the host's texel buffer limits permit it.
Draw records grow within the allocator page. The host draw-count limit
and the number of available root views bound each group independently.
Graphics state changes and ordering commands end the group. The option
requires native mutable descriptor heaps, mesh shaders with draw parameters,
and indirect count support. It remains opt-in pending native timing.

With `XS_EI_MERGE=1`, `VKD3D_CONFIG=mesh_batch_addresses` selects an
address-backed layout on devices with buffer device addresses. The command
allocator retains the draw records and their backing buffers. Each shader
read checks the visible root range. This layout does not reserve the
extra descriptor set needed for counted texel views. Storage-buffer SRVs
require direct NonWritable decorations. External stores, atomics and
unclassified store destinations prevent grouping. Address records use the
same tail limit as the ordinary root view. Misaligned or unavailable SSBO
addresses fall back to ordinary execution. For texel roots with
`XS_SPARSE_BUFFERS=1`, a sparse-capable device can also publish a counted
texel pipeline if the extra descriptors fit. Ordinary indirect execution
remains available during compilation.

Use `XS_EI_MERGE=2 XS_INDIRECT_CLAMP=0 VKD3D_CONFIG=mesh_batch_addresses`
to group single mesh draws directly from one argument buffer. The second
offset sets the stride (12 to 252 bytes in multiples of four). A changed
stride, a different source, an ordering boundary or a full batch ends the
run. The allocator keeps the source alive for replay. This mode requires
the address layout and uses ordinary draws if an address cannot be resolved.
It does not validate or clamp GPU-generated arguments. Enabling the clamp
selects the counted path instead. Both modes are off by default.

Run `--guest-strides` in direct mode to check gaps, repeated offsets and
backward steps with changing argument contents across three submissions.
`--guest-two-sources` alternates buffers and drops the caller's reference
before replay. `--guest-wide` exercises the 256-record boundary.

Run the guest fixture with the shader pair from `--address-guest-records`
and the ordinary pair from `--ordinary` for texel roots or `--ordinary-ssbo`
for SSBO roots. The latter translator mode checks that a writable buffer,
store, copy, atomic or image write prevents grouping. Use `--guest-ssbo`
to require an SSBO root, check the address and range, and verify two
submissions with different arguments. `--guest-null-root` checks a null
root in the second draw. `--guest-offset-view-oob` checks the root's byte
range after rebasing. `--guest-address-fallback` rejects the second address
and checks both the earlier counted draw and the ordinary indirect draw.
For `--guest-paged-table-split`, use the mesh module from `--address-table-records`
and compile the counted fragment with `-DCOUNTED -DADDRESS_RECORDS`.
`--guest-sparse-mix` takes the address pair, the mode, the ordinary pair,
and the texel pair from `--shared-guest-records`. It records mixed backing
in one guest list and remaps the sparse root between fenced executions.
`--guest-sparse-mix-control` omits the counted texel variant for comparison.
This path remains opt-in pending gameplay validation.

Use `--time-guest-short-groups` and `--time-guest-short-control` to time
recording and close with a scissor change every four draws. For the control
set `XS_EI_MERGE=0 XS_INDIRECT_CLAMP=0` and keep the same shader arguments.
Use `--time-guest-short-fence` and `--time-guest-short-fence-control` for
a shorter list with all argument records active. Each of five submissions
includes warmup draws and runs through fence completion. Compare the first
submission separately. These timings include queue and host wait costs.

Build `nonuniform-index.c` against the in-tree XS compiler and run with
`XS_SPV_ANA=0 XS_SPV_OPT=0` to exercise raw descriptor indexing before
uniformity analysis and SPIR-V optimization. Two buffer loads reuse one
dynamic heap index. The test requires exactly one `NonUniform` decoration
on the shared index and on each access chain. Pass an optional output
filename and check the module with `spirv-val --target-env vulkan1.3`.

Build `structure-address.c` against the in-tree XS compiler and pass an
existing directory for the 16 modules. Run `spirv-val --target-env vulkan1.3`
on each. The fixture checks the word stored to the UAV through the guarded
read in both texel and storage buffer modes. It covers scalar copies, a
selected lane, an inactive source lane and an agreeing branch. A conflicting
high word, nonzero upper address, unrelated node test or overwritten vector
must prevent recovery.

For execution, bind a storage texel buffer at set 0 binding 0, a heap at set
3 binding 0 and a table index in push constant word 0. Put a raw view at
table index + 2, with a different value in the first table entry. The
direct, lane and diamond cases should copy the word at byte 24 to the first
word of every 32-byte output record in a group of 32. An absent view or the
inactive case should yield zero. The conflicting cases test analysis only.

Build `sampler-waterfall.c` against the in-tree XS compiler to test direct
sampler loads copied through VGPRs on complementary EXEC paths. The fixture
checks the sampler operand of emitted SPIR-V and counts retry loops. It
expects slot 3 and a single pass when all active lanes agree. Conflicting
loads, partial copies, overwritten registers and changed mask logic must
retain the retry loop. Pass an existing output directory to write the
modules for `spirv-val --target-env vulkan1.3`. This is a translation test.
It does not execute the negative cases, which include invalid shader inputs.

Build `compute-loop-arm.c` against the in-tree XS compiler. It checks that
a branch over a complete compute loop gets a single outer guard. A second
entry to the loop or a workgroup barrier must prevent grouping. Run both
the default compiler and `XS_SPV_STRUCTURED=0`. The structured cases check
for an actual conditional edge to the outer join. A switch with just a
default target does not skip the loop. The test also checks that a
single-entry suffix needs at most one PC comparison.
The mesh cases check that a wave can skip a single-entry loop before output
allocation. An alternate entry, a preceding barrier or an earlier allocation
must prevent grouping. The allocation and its barrier must stay outside the
conditional. Pass an existing directory to save the seven compute modules
for Vulkan 1.3 validation. To check execution, dispatch one group with a
storage texel buffer at set 0, binding 0. Read four 32-bit words at
each lane's 32-byte stride. Lanes 0–31 write (5, 7, 9, 9).
In `skip.spv` and `barrier.spv` lanes 32–63
write (17, 18, 9, 22). In `alternate.spv` the second entry skips the
assignment of 18 and the second word remains 7.

The two suffix cases use a different loop. Lanes 32–63 write
(17, 18, 12, 10) in `suffix.spv` and (11, 7, 9, 10)
in `break.spv`, where the loop exits into the middle of the suffix.
Lanes 0–31 still write (5, 7, 9, 9) in both cases.

Run the same test with `XS_SPV_CS_NATURAL_LOOPS=1` to exercise a loop
whose initial test follows the body in the instruction stream. The
translator orders reducible compute blocks around their natural loop
headers and retains the original guest PCs. It falls back to the original
translation if a proven iteration count exceeds the normal compute loop
limit. Programs with workgroup barriers, hardware traversal, unsupported
graphs or diagnostic overrides also keep their existing translation.
The option uses separate compute cache keys and is off by default.

For both `pretest.spv` and `pretest-sync.spv`, lanes 0–31 write
(5, 7, 9, 9) and lanes 32–63 write (17, 7, 9, 9). Only the former
module should change when the option is enabled. Compare the output
words and the untouched four words at the end of each lane's stride.

Build `shift-wrap.c` against the same XS compiler objects. With the default
optimizer it checks logical shifts after both wrapping and bounded 32-bit
additions and subtractions. Pass a directory to save `shift32.spv` and
`shift64.spv` for Vulkan 1.3 validation. Dispatch one group with a storage
texel buffer at set 0, binding 0, initialized to 512 guard dwords. For each
local index `i` below the wave size, the four dwords at byte offset `32*i`
must equal `(~i + 4u) >> 2`, `(i - 4u) >> 2`, `((i & 15u) + 4u) >> 2`
and `((i | 4u) - 4u) >> 2`, evaluated with 32-bit unsigned arithmetic.

Build `image-lanes.c` with the same compiler objects and run it without
arguments. The 24 Wave32 and Wave64 cases exercise a table load, an
eight-word copy into vector registers, scalar register reuse and a
readfirstlane sequence before an image load. The tool checks the image
translation report and the workgroup size for distinct low and high
EXEC masks. It expects unknown image bindings for deliberately broken
copies, including a clobber on the loop backedge. These negative cases
are compile-only and can emit expected translation warnings.
All remaining dwords retain the guard value.

The opt-in `XS_TESS_MESH_1D=1` recognizes tessellation-domain mesh entry
points in PSV0 runtime info version 3 or later. Some producers populate
only the X count of a three-word indirect mesh record. In that case the
host would launch zero groups. For this convention a private compute pass
converts active `(x,0,0)` records into `(x,1,1)` in scratch at the point of
execution. It respects the count buffer and mesh limit. A zero X stays
inactive. The option leaves ordinary mesh pipelines, amplification shaders,
direct dispatches and multi-argument signatures alone. The older explicit
`XS_INDIRECT_CLAMP` diagnostic is independent and can affect other draws.

Build `domain-args.c` with the same XS compiler objects and link flags as
`mesh-record-translate.c`. Run against the bundled D3D12 backend. Each
optional argument is a DXBC file path prefixed with `+` for an expected
domain mesh or `-` for a negative control. The fixture checks the parser
and dispatches the actual conversion kernel with sparse records, a count
limit, inactive and multidimensional examples, and padding sentinels. It
checks the input is unchanged. For live validation compare a close and
distant view of the same terrain. Look for `Converting tessellation mesh`
and check surface color, material and depth along with frame time. The
extra dispatch and barrier per execute can cost time. Keep this opt-in
until other domain producers, shadows and performance are verified.

With `XS_TESS_MESH_1D=1 XS_EI_BATCH=1 XS_EI_MERGE=0`, opt in to
`XS_EI_DOMAIN_BATCH=1` to share a conversion dispatch across consecutive
read-only, mesh-only domain draws. Each execute must request one record
without a count buffer. Adjacent offsets on the same backing must be 32
bytes apart. A group holds at most 64 records. Closing the group publishes
its exact length, so the GPU reads only the requested records, including
on resubmission. Barriers, possible writers and list cuts end the group.
The original draws retain their state and order. The ordinary conversion
preserves multidimensional arguments. With other clamps disabled compare
the fourth `FRAME_T ei_clamp` counter (mesh conversions) and `ei_window`
(additional records served). Both count recording activity.

On a mesh-capable device build the two test modules and run the fixture
with the switches above and `XS_INDIRECT_CLAMP=0`.

```sh
glslangValidator --target-env vulkan1.1 --target-env spirv1.4 -V -S mesh -DDOMAIN_MESH=1 -o domain.mesh.spv domain-batch.glsl
glslangValidator --target-env vulkan1.1 --target-env spirv1.4 -V -S frag -o domain.frag.spv domain-batch.glsl
spirv-val --target-env vulkan1.1spv1.4 domain.mesh.spv
spirv-val --target-env vulkan1.1spv1.4 domain.frag.spv
mesh-root-record.exe domain.mesh.spv domain.frag.spv --domain-batch
```

Repeat with `XS_EI_OPT=0` for legacy barriers. For the control, use
`XS_EI_DOMAIN_BATCH=0` and replace `--domain-batch` with `--domain-control`.
The fixture checks six groups versus 75 individual conversions, all 75
records and rendered pixels on both submissions. Run the translator with
`--ordinary-ssbo` to check the write exclusions separately.

Build `mesh-record-translate.c` against the in-tree XS compiler. Run it with
`--ordinary` and `--shared-guest-records` to generate the two shader pairs for
`mesh-root-record.c`. For a backend that lacks `vkd3d_add_mesh_batch_view`,
use `--guest-records` for the counted pair. Pass the counted mesh and pixel modules, `--guest` or
`--guest-split`, then the ordinary mesh and pixel modules. The split mode
changes the scissor between draws. `--guest-control` takes the same arguments
and runs with `XS_EI_BATCH=1 XS_EI_WINDOW=0` and merge disabled. Each mode
checks fenced readbacks after changing a source argument on resubmission.
`--guest-full` uses the same arguments as `--guest` and checks 65 draws.
`--guest-wide` checks the clamp table boundary with 257 draws, and
`--guest-unique-views` checks the descriptor limit with 65 distinct root views.
To measure just descriptor recording and
publication, pass the two modules from the default translator mode followed
by `--time-views`. This times recording and closing lists with 64 batches
of 64 views each, without submitting them or timing allocator resets.
`--time-guest` takes the same arguments as `--guest` and measures guest
recording and close without submitting the list. `--guest-offset-views`
checks two root offsets in one buffer. `--guest-offset-view-oob` reads past
the second root's tail. `--time-guest-offset-views` cycles through 64 root offsets.
`--time-guest-offset-fence` submits every recorded draw and measures fence time.
`--guest-fallback`
follows a counted group with a direct mesh draw using partial constant
updates and a different root SRV. For `--guest-table` and
`--guest-paged-table`, substitute the mesh module from `--shared-table-records`
and the two versions of `mesh-root-table.frag` compiled with and without
`-DCOUNTED`. Compile the counted fragment with `-DSHARED_ROOT_VIEW`.
For the earlier backend, use `--table-records` and omit `-DSHARED_ROOT_VIEW`.
These modes change the table inside the counted group, then
read a third table through ordinary multi-record indirect execution.
The `--materialize` mode accepts a captured root signature, mesh shader and
pixel shader followed by `--materialize`. It holds counted pipeline creation,
checks that the ordinary pipeline binds during the hold, then releases the
counted pipeline and checks that it becomes available. `--materialize-fallback`
uses the same inputs and forces counted creation to fail after the ordinary
bind. Neither mode submits captured shader work. Use an isolated software
Vulkan runner for these fixtures on a desktop host.

## Descriptor publication

Build the fixture against the matching Wine headers and run it with the
matching wined3d in an isolated software Vulkan prefix.

```sh
x86_64-w64-mingw32-gcc -O2 -Wall -iquote ../../include -o descriptor-publication-parity.exe \
    descriptor-publication-parity.c -ld3d12 -ld3dcompiler -luuid
```

The default test writes descriptors after command-list close with two CPU
writers and checks the GPU result after each submission. It alternates
ordinary updates with grouped updates. For virtual heaps, use
`--before-recording` to publish the same writes before binding the table.
With Vulkan descriptor sets, add `--scarlett` as the first argument to
enable Scarlett table support and exercise worker retirement. The test
still binds its native D3D12 tables through the ordinary command list.

With Vulkan descriptor sets, `--group 32768` measures grouped, permuted
image copies. `--cbv-group 32768` creates new constant-buffer views over
alternating banks of tagged data and checks a different table entry each
pass. Both modes accept a power-of-two count through 32768, defaulting to
8192. They check all 16 passes and report mean CPU time for the writes and
submission separately over the last 12. Keep validation enabled for
correctness checks and compare timing runs under the same validation
settings. These times measure CPU overhead in the fixture.

## CPU scratch buffer descriptors

Run `xs-native-srv-parity.exe --scratch-inline` and
`xs-native-srv-parity.exe --scratch-inline-paged` with the matching XS build.
These tests copy raw and structured address-only SRVs through guest memory
and CopyDescriptorsSimple, recycle and release the source heap, and bind the
copies before and after a replacement backing at the same address. The paged
case spans two guest pages. Both cases check the buffer identity used to
publish indexed draw counts. An inline view must match the installed host
range of the live arena even when its resource pointer is empty. The tests
reject a different backing, a transient copy, an incomplete slot and a
read past either the view or the buffer. Explicit resource views, non-default swizzles,
out-of-range views and typed formats must retain their host descriptors.
Run `--paged` separately to exercise host page eviction and republication.

Run `--scratch-rebind` with the default lockless check to exercise a short
paged table. Switching between a 20-byte raw view and five four-byte
records at the same address must update the shader-visible record count.
Use `XS_DESC_LOCKLESS_SYNC=0` for the locked control.

Set `XS_DEFER_PEND_FLUSH=0` for `--paged-pending`, `--paged-victims`,
`--paged-pending-clean`, `--paged-pending-sparse` and `--paged-pending-dense`.
These cases drain newly mapped pages at bind time. The last three also
check that replacing a raw view with a four-byte stride at the same
address and record count quadruples the byte range.

## Transient upload lifetime

Run `root-buffer-view-parity.exe` without arguments for ordinary D3D12.
On a device with Scarlett storage buffer support, compile
`glslangValidator -V root-buffer-bias.comp -o root-buffer-bias.comp.spv`
and pass the resulting SPIR-V path as the single argument for the private
root layout. It checks all sixteen combinations of input and output dword
offsets modulo 16 bytes, including aligned rebinds and address reuse.
It also changes a graphics root binding between compute setup and dispatch
to check that the compute offset survives.
Both tests check 576 results. Build wined3d and d3d12_xs together.

On a capture frame, `STAGE_SUPERSEDED` counts whole-slot updates replaced
by a newer eligible snapshot before the same submission. `XS_STAGE_TIMING=1`
also logs them outside captures. Held updates stay in submission order.

F7 also records one `CAPTURE_WATCH` line per placed-buffer scan. Compare
the current population and byte ranges of implicit root buffers with
the whole placed set. Ranges can overlap. Hidden and partially visible
buffers keep their GPU backing. The upload counters measure CPU traffic
in that submission. Use the title log for a trend across captures.

Run `xs-native-srv-parity.exe --root-window` with implicit mirrors enabled.
Several compute command lists bind different high addresses concurrently.
A graphics list then binds a lower address in the preceding 64 KiB frame.
The test checks that they share a single host buffer bounded by inaccessible
pages and that writes made after Close reach both ends of a fenced readback.

Run `xs-native-srv-parity.exe --snapshot-pressure` and
`xs-native-srv-parity.exe --snapshot-fence` with the matching XS build and
the default submit-time snapshot refresh. The first case preserves the
reserved zero range, fills all four quarters with root CBVs and records
one more binding before submit. The second forces a wrap while the next
quarter has an incomplete fence.
Both change the guest words after Close and check the recorded GPU addresses
by reading back copies after queue completion. The fence case also checks
that a busy quarter did not advance its generation.

Run `xs-native-srv-parity.exe --mirror-spills` to fragment all four quarters
and force 64 multi-page views into disjoint overflow slices. The test
interleaves them with native SRVs and checks that rebinding in reverse order
preserves each backing address and view extent. It collects the upload
buffers during binding, changes overlapping guest ranges after Close and
compares every byte of the GPU copies on two submissions. It also reports
the number of backing buffers so individual allocation fallback is visible.

Set `XS_MIRROR_RESERVE_MB` to prepare system upload buffers when the shader
ring is initialized. This opt-in reserve accepts 16 through 1024 MiB,
is capped at one sixteenth of available RAM and rounds down to 16 MiB
blocks. The ordinary overflow allocator takes slices from them and can
grow on demand. A partial reserve remains usable if allocation fails.
The reserve changes neither the ring size nor the reuse rules for a slice.

Run `--mirror-spills` with `XS_MIRROR_RESERVE_MB=47 XS_TEST_MIRROR_BLOCKS=2
XS_TEST_MIRROR_LARGE=1` to check two preallocated blocks with no further
allocations on the overflow path. Repeat with `XS_TEST_MIRROR_FAIL=2`
and `XS_TEST_MIRROR_BLOCKS=1` to fail the second allocation. Check the
entirely on-demand path with `XS_TEST_MIRROR_FAIL=1` and
`XS_TEST_MIRROR_BLOCKS=0`. The latter two runs must grow during binding.

Run `xs-native-srv-parity.exe --stage-layout` and `--read-layout` to
check all 16 four-page visibility patterns, invalidation of an empty
range on reservation, and the original prefix query. The staging query
certifies a prefix only if no other readable run follows within the
reservation. The proof covers the layout. Write detection still samples
the bytes at submission.

Use `--read-layout-pair` and `--read-layout-batch` on the same executable
to check cross-region views and batched queries. The single and paired
tests also change protection across a disjoint range larger than 32 MiB.
The cached layout must survive that change and expire when the change
extends into the watched region.

Run `physical-write-watch-parity.exe --texture-events` to check loss flags
for short reads and full notification queues, coalescing at the limit
and reset on the next drain.

Run `physical-write-watch-parity.exe --storage-pages` with the GameOS
memfd pool. It checks that in-flight DirectStorage writes invalidate
physical mirrors, reach remapped watch aliases and retain freed frame
IDs until the last writer is done. It temporarily reserves the unused
frame IDs in its own process without faulting in their contents.

Build `storage-page-parity.c` as a 64-bit console fixture with the same
Wine headers and kernel32 imports. Run it under `WINE_GAMEOS=1` with
the matching xcrdapi, xmem and Unix ntdll. It checks the public queue,
status and event path for scattered memory, partial DEFLATE, errors and
file reads. A retained physical view should publish storage events with
no temporary mapping events. Use `--mapped` with a file-backed physical
pool or a pre-change runtime to require the fallback path instead.
The fast path accepts up to 64 physical frames. Fragmented file reads
and decodes above 1 MiB use the mapping window to bound worker scratch.

Run `physical-write-watch-parity.exe --private-delta` to check two readers
of the same private memory across a pending write, an explicit reset, a
batch collection, loss of access and replacement at the same address.
`xs-native-srv-parity.exe --mirror-private` replays a closed command list
13 times and compares both complete 4 MiB readbacks after each fence. It
also writes across digest boundaries and resets a subset of the dirty
pages before submission. Repeat with `XS_STAGE_PRIVATE_WATCH=0` and
`XS_COALESCE_MS=0` for the whole-buffer comparison.

Use `XS_COALESCE_MS=0` for `--mirror-unreadable`, `--mirror-restore`,
`--mirror-pieces` and `--mirror-remap`. These compare fenced readbacks
of adjacent 4 MiB views with the expected contents, including the full
zero area, a write after Close, a gap inside a view, a guard, a decommit,
and a return to the original bytes. A wholly inaccessible new view reads
zero. A populated view retains its previous image while wholly hidden.
Repeat with `XS_STAGE_LEGACY=1` for snapshot refresh and with
`XS_STAGE_UNLOCK=0` for a fresh mirror filled under the lock.

For the unbound heap scan set `XS_DESC_WATCH_SCAN_UNMAPPED=1` and
`XS_COALESCE_MS=0`. Run `--paged-submit-map`, `--paged-submit-map-guard`
and `--paged-submit-map-clear`. The test evicts a dynamic page and submits
a separate recording so bound-table refresh cannot mask the result.
Check that a protected neighbour keeps its guard and becomes readable
after restoring access.

With `XS_COALESCE_MS=0`, run `xs-native-srv-parity.exe --mirror-handoff`
and `--mirror-handoff-large`. They stop an independent descriptor copy in
its completed-epoch query, submit another read of the same mirror behind
a host fence, and let the copy finish. Fenced readback must show the old
word on the blocked list and the new word on its next execution. The
256-byte case covers a captured update and the 2.5 MiB case a fresh
read from guest memory under the publication lock.

Run `xs-native-srv-parity.exe --mirror-density` with a 512 MiB or larger
transient ring. The test records 1,048,704 distinct 16-byte views on one
list, then changes four guest words after Close. It checks the reference
count and reads back the first and last views and the two views on either
side of the former tracking limit. A full tracking table could previously
leave a view with its initial bytes even when the ring had space.

## Large upload pages

Set `XS_LARGE_UPLOAD_SLABS=1` to place upload pages larger than 1 MiB
and up to 8 MiB in shared 32 MiB upload heaps. This opt-in path keeps
the normal allocator leases and 256 MiB idle page budget. It limits
shared heaps to 512 MiB per device. A page keeps its range while it
is cached. Unused heaps are released as their last ranges are returned.
Larger pages, allocation failures and overflow use dedicated resources.

Run `xs-transient-snapshot.exe` with
`XS_TEST_STAGE_GROWTH=1 XS_TEST_STAGE_SERIAL=1` with the option off
and on. The second run also checks alignment, overlap and byte retention
across mixed sizes after cache eviction. Run separately with
`XS_TEST_STAGE_OWNER=1 XS_TEST_STAGE_READBACK=1` for repeated submission
and with `XS_TEST_STAGE_OWNER=1 XS_TEST_STAGE_REVERSE=1` for concurrent
recording. To check dedicated allocation after all 16 heaps fill, use
`XS_LARGE_UPLOAD_SLABS=1 XS_TEST_STAGE_OWNER=1 XS_TEST_STAGE_SERIAL=1 XS_TEST_STAGE_UPLOAD_LIMIT=1`.
This test retains 520 MiB of uploads in one recording before resetting
the allocator.

## Raw resource sweep under memory pressure

To check texture spill heap ownership in `raw-sweep-parity.exe`, use
`XS_TEST_POOL_BUDGET=1 XS_TEST_POOL_BUDGET_MIXED=1 XS_TEST_POOL_BUDGET_REUSE=1 XS_VRAM_BUDGET_MB=80 XS_RELEASE_FRAMES=0`.
Run with `XS_TEST_SPILL_HEAPS=0`, then with
`XS_TEST_SPILL_HEAPS=2 XS_SPILL_HEAP_RESERVE_MB=128`. Only the fifth
16 MiB texture should consume a reserved heap. A retired local range
must remain eligible ahead of any spare. Run again with
`XS_TEST_SPILL_HEAPS=1 XS_SPILL_HEAP_RESERVE_MB=95` to test rounding and
ordinary growth after exhaustion. Repeat for buffers by adding
`XS_TEST_POOL_BUDGET_BUFFER=1` and using `XS_SPILL_BUFFER_RESERVE_MB`
for the requested size. Set both reserves to check that each pool
consumes only heaps of its own type. Both reserves are off by default.
It trades device initialization time and host RAM for fewer driver calls
during explicit L0 growth. Each request accepts up to 16384 MiB, rounded
down to whole 64 MiB blocks. The combined reserve uses at most 16384 MiB
and at most one quarter of available physical memory, with texture heaps
allocated first. Ordinary growth remains available after exhaustion.

Run `raw-sweep-parity.exe` with `XS_TEST_POOL_BACKING=1 XS_VRAM_BUDGET_MB=256 XS_RELEASE_FRAMES=0`
and repeat with `XS_TEST_POOL_BUDGET_BUFFER=1`. On a discrete adapter the
fixture redirects one DEFAULT pool block and one committed render target
to L0 below XS. It verifies the actual backing through both heap and
resource, the VRAM charge and local-first reuse after fenced retirement.
Add `XS_TEST_POOL_FIT_LARGE=1` to exercise the indexed search after table
growth. On UMA it checks the requested-placement fallback. With a test Vulkan
layer that rejects the first local 64 MiB block and 4 MiB render target,
set `XS_TEST_POOL_DRIVER_FALLBACK=1` to exercise the backend's retry
instead of redirecting the calls. This mode requires distinct memory types.
For a driver with compact buffer support, add `XS_TEST_POOL_COMPACT=1`
in the buffer case to verify sub-64 KiB reuse on the spilled DEFAULT heap.

For descriptor page reactivation, build `raw-sweep-parity.c` with the matching
private header and set `XS_TEST_RAW_REACTIVATE=1 XS_TEST_SWEEP_INDEX=1
XS_RAW_SWEEP=1 XS_RAW_SWEEP_MS=1000 XS_RAW_IDLE_MS=2000`. Run with
`XS_RAW_SWEEP_ASYNC=0` and `=1`. After one idle sweep a write to a neighbouring
slot repopulates the page. The fixture checks the original texture by fenced
readback before and after a storage write. Repeat with `XS_TEST_RAW_DEFERRED=1`
to include a storage write while the page is still absent.

For a concurrent cache miss, build `raw-sweep-parity.c` with the matching
private header and set `XS_TEST_RAW_PUBLICATION=1 XS_TEST_SWEEP_INDEX=1
XS_RAW_SWEEP=1 XS_RAW_SWEEP_MS=1000 XS_RAW_IDLE_MS=2000`. Run with
`XS_RAW_SWEEP_ASYNC=0` and `=1`. Two callers create views of one address in
different descriptor pages. The fixture blocks both at pool allocation and
checks that they share a single cache entry and one live pool slice. It
reads the shared texture back before eviction, then checks the surviving
texture across eviction and retirement. Repeat separately with
`XS_TEST_UAV=1` for writable views or `XS_TEST_SWEEP_ALIAS=1` for a second
shape at the same address. Those variants check the shared backing by
identity and read back only the surviving texture.

Build `raw-sweep-parity.c` with the matching private header. Set
`XS_TEST_SWEEP_BACKLOG=1 XS_VRAM_BUDGET_MB=256 XS_RAW_IDLE_MS=2000 XS_RAW_SWEEP_MS=1000`
and run once each with `XS_RAW_SWEEP_ASYNC=0` and `=1`. The two-slot heap
exercises 4,353 raw views without a large native descriptor set. A single
scan confirms the idle set after the first observation. Three presents
drain it while retaining both views reused after the first batch and the
original live binding. Add `XS_TEST_SWEEP_STOP=1` to exit with a pending batch.
For asynchronous cleanup, add `XS_TEST_SWEEP_BORROW=1` and run with
`XS_STATIC_PRIVATE_WATCH=1` and `=0`. After the worker selects candidates,
the fixture holds the corresponding snapshot flag through application of
the entire batch. All views must survive. After the flag clears, the next
scan must drain the idle views while preserving reactivated bindings.
Repeat the backlog test with `XS_TEST_SWEEP_TAIL=1` to put the two slots on
a partial page after a full rotation of empty descriptor stripes. In async
mode this also publishes an idle view into the first empty page between
the worker scan and application. It must survive all three batches. Compare
the default page locks with `XS_DESC_STRIPE_LOCK=0` for global exclusion.
Separately, `XS_TEST_SWEEP_DENSE=1 XS_TEST_SWEEP_INDEX=1` fills the fixed
descriptor range from slot 16 to the start of the ring with ordinary views.
The bitmap must exclude those views while retaining the live raw descriptors.

Run `raw-sweep-parity.exe` with `XS_TEST_RETIRE_WINDOW=1` to check a pooled
texture released before later work enters the host queue. The test advances
the queue fence manually and checks that continued submissions cannot starve
retirement. Add `XS_TEST_RETIRE_HELD=1 XS_COALESCE_MS=1000` to test an actual
deferred command list through a zero-plane present. Rebuild the fixture with
the matching private header. In a title log, `RETIRE_WINDOW` counts newly
delayed entries whose original release fence had already passed. An entry
can appear at both the CPU handoff and GPU completion stages. The counters
measure exposure to late submissions, without asserting a particular draw
used the retired object.

Under pressure each present examines at most 2,560 previously confirmed
candidates and removes at most 2,048 copies. The next present rechecks the
remaining candidates against current ownership, generation and age. The
host retirement fence and grace period still apply. The `RAW_SWEEP` line
reports the completed scan and cumulative application time across batches.

## GameOS worker placement on hybrid Linux CPUs

On a host with separate performance and efficiency cores, adjacent console
processor numbers can place an entire worker pool on just a few physical
cores. Set `WINE_GAMEOS_FAST_CORES=1` for an opt-in trial. Wine can then
expand a pool's affinity to all performance CPUs allowed at startup and
by the current process mask. Affinity queries return the expanded mask.
Leave the setting unset for applications that rely on disjoint pools.

Only multi-CPU requests contained in the preferred class on the same
process qualify. Single-CPU pins, mixed requests and normal Windows
processes keep their usual behavior. The policy requires a complete
single-group topology with both CPU classes.

Build `gameos-worker-affinity.c` with a 64-bit MinGW compiler. Pass the
expected performance CPU mask in hexadecimal with GameOS and the option
enabled, or pass 0 for a control. Allow at least four performance CPUs.
The test narrows its own process mask and checks the effective affinity
of both its own thread and a suspended worker.

## GameInput evdev regression test

The Linux fixture links the built Unix backend with simulated device I/O.
It holds discovery open until the caller has submitted two motor updates,
then checks coalescing, explicit stop and slot replacement. A five-second
alarm catches deadlock. Run from the configured build directory with
`src` set to the Wine source directory, using Bash for brace expansion.

```bash
make dlls/gameinput/gameinput.so
cc -O2 -Wall -DWINE_UNIX_LIB -D__WINESRC__ -Iinclude -I"$src/include" \
    "$src/tools/xs-replay/gameinput-evdev.c" dlls/gameinput/unixlib.o \
    -pthread -Wl,--wrap={clock_gettime,open,read,write,close,ioctl} -o gameinput-evdev
./gameinput-evdev
```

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

On Linux, build with `GFXRECON_ENABLE_USERFAULTFD=ON` to try
`GFXRECON_MEMORY_TRACKING_MODE=userfaultfd`. The patch includes the kernel
header before checking for its feature macros. The layer can then record
changed pages from its shadow mapping. Check the capture log for a fallback
to `mprotect` and compare the replay to its live screenshots.

## Pack repeated uploads during capture

Unassisted memory tracking records the mapped ranges at each submit. Use a
named pipe in place of the capture file to pack that stream as it arrives.
Create the pipe at the actual filename the layer opens, including its trim
suffix. Start the packer before asking the layer to capture.

```sh
mkfifo "$scene/wine_trim_trigger.gfxr"
python3 tools/xs-replay/pack-uploads.py pack \
    "$scene/wine_trim_trigger.gfxr" "$scene/wine-packed.gfxr" \
    --max-bytes "$capture_budget_bytes"
```

Keep `wine-packed.gfxr` and `wine-packed.uploads.gfxa` together with their
original names. The main trace uses GFXReconstruct's existing asset references
to replay each upload in order. The packer keeps each recording thread ID in
its reference, where expansion can restore it. Vulkan replay ignores that ID,
so the packer compares the remaining bytes before sharing an upload across
threads. The limit covers both output files. Check the packed
trace with the pinned `gfxrecon-info` before starting replay.

The same pack command accepts an existing trace. For a trace with a truncated
final block, `--allow-incomplete` preserves its tail for inspection. Use
`pack-uploads.py expand "$scene/wine-packed.gfxr"` to recover the original
byte stream on stdout.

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

## RenderDoc frame captures

The runner also accepts a single RenderDoc Vulkan capture or two consecutive
captures.
Use a [RenderDoc 1.47](https://github.com/baldurk/renderdoc/releases/tag/v1.47)
build with native Wayland support for the capture. Each RDC stores the GPU
state at its original frame boundary.

Use `rdc-initial.py` to read image bytes or a device-memory range from that
boundary without starting Wine or opening a Vulkan device. Given two
consecutive captures, bytes preserved at the start of the second capture can
serve as a checkpoint for the first frame's GPU writes. Check that the resource
survives the present and that the second capture records its initial contents.
Resource IDs are the captured Vulkan IDs. For a placed buffer, use its bound
device-memory ID and the binding offset plus the desired offset within the buffer.
Images are saved in RenderDoc's raw subresource order.

```sh
python3 tools/xs-replay/rdc-initial.py "$second_capture" \
    --extract "$image_id" "$scene/saved-image.raw" \
    --extract "$memory_id:$offset:$size" "$scene/saved-buffer.raw"
```

The extractor supports LZ4-compressed Vulkan captures from RenderDoc 1.47 and
uses the local `liblz4.so.1`. Its working memory is independent of capture size.

Use `--buffer-bindings` to find the device-memory ID and binding offset for a
captured buffer. Add the desired offset within that buffer before passing the
result to `--extract`.

```sh
python3 tools/xs-replay/rdc-initial.py "$capture" --buffer-bindings "$buffer_id"
```

Use `--buffer-copies` to list recorded Vulkan buffer copy regions that read or
write the selected buffer IDs. The first column is the capture offset. Pass
it to the headless helper's `--events` mode to find the copy's position in
submission order.

```sh
python3 tools/xs-replay/rdc-initial.py "$capture" --buffer-copies "$buffer_id"
"$scene/renderdoc-replay" "$capture" --events "$copy_offset"
```

For large Vulkan captures, apply `renderdoc-spill.diff` to that revision before
building. It compresses the temporary initial-state files with LZ4. Choose a
capture directory with space for those files and both finalized RDCs. To enable
spill batches, pass `--opt-soft-memory-limit 768` to `renderdoccmd capture`.

Apply `renderdoc-coherent-maps.diff` to bound the upload ranges kept in memory
during capture. RenderDoc still records each persistent mapping in full at its
first use. Later submissions compare 1 MiB windows independently. A large
unchanged span between two writes then consumes capture memory only up to the
edges of those windows. The resulting capture uses standard RenderDoc chunks.

Apply `renderdoc-replay-shader.diff` before building to substitute Vulkan shader
modules as RenderDoc opens the capture. The baseline and replacement then both
use the full capture replay with its original command buffers and temporal state.

Use `--spirv-replacement-map shader-map.tsv` with `xs-replay.py` to test multiple
shader replacements in both Wine captures. Each line contains the absolute path
to the captured module, a tab, and the absolute path to the replacement. The
runner validates the modules and their interfaces, saves both presentations, and
records how many shader resources matched in each frame.

For a single capture, the headless helper accepts the same map.

```sh
"$scene/renderdoc-replay" "$capture" --compare-map baseline.png shader-map.tsv edited.png
```

For repeated runs, apply `renderdoc-replay-pipeline-cache.diff` and set
`RDOC_XS_REPLAY_PIPELINE_CACHE` to a writable file in the scene directory. The
replay can reuse driver-compiled graphics and compute pipelines from that file.
It retains up to 1 GiB of pipeline data and logs the required size if the driver
produces a larger cache.

Set `RDOC_XS_REPLAY_SERIAL_PIPELINES=1` when concurrent driver pipeline
compilation exceeds the replay's memory budget. The headless helper enables
RenderDoc's single-threaded pipeline compilation for the current process.
Keep RenderDoc's job workers available for the rest of the replay.

### Check pipeline queue ordering

The first draw or dispatch promotes an outstanding preload ahead of other
preloads in its worker class. If translation moves a requested job into a
heavy or giant queue, it retains that priority. An active mesh pair can
still block selection, and a running driver compile runs to completion.
The host compiler memory limits and wait budgets continue to apply.

Run the portable queue test with assertions enabled to compare promotions,
duplicate references, ring growth, wraparound and removal past a busy pair
against two FIFO lists.

```sh
cc -std=c11 -O2 -Wall -Wextra -I"$wine_src/dlls/d3d12_xs" \
    "$wine_src/tools/xs-replay/pso-queue.c" -o "$scene/pso-queue"
"$scene/pso-queue"
```

### Prepare a Wine pipeline cache offline

Use `warm-compute.c` to compile captured guest compute shaders through a built
Wine XS device. It takes one captured root-signature blob followed by any number
of captured shader blobs that use it. It reports how long each pipeline takes
to become ready and flushes the Vulkan pipeline cache on exit.
The default wait is 180,000 ms per shader. Set `XS_WARM_COMPUTE_TIMEOUT_MS` to
allow a longer cold compile or use `0` to wait until the worker finishes.

```sh
x86_64-w64-mingw32-gcc -D_UCRT -D__WINESRC__ -D__WINE_PE_BUILD \
    -mlong-double-64 -mcx16 -I"$wine_build/include" -I"$wine_src/include" \
    -I"$wine_src/include/msvcrt" -I"$wine_src/dlls/d3d12_xs" \
    "$wine_src/tools/xs-replay/warm-compute.c" -lucrtbase -o "$scene/warm-compute.exe"

wine_path() { printf 'Z:%s' "${1//\//\\}"; }
cache_path=$(wine_path "$scene/wine-pipelines.cache")
XS_PRECOMPILE=1 XS_VK_PIPELINE_CACHE=1 XS_VK_PIPELINE_CACHE_PATH="$cache_path" \
    "$wine_build/wine" "$scene/warm-compute.exe" \
    "$(wine_path "$root_blob")" "$(wine_path "$compute_blob")"
```

Use absolute paths and select the root signature and shader blobs from the
same capture. Build the helper against the source for the `d3d12_xs.dll` it
will load, because it reads the DLL's internal pipeline state. Rebuild the
helper when updating Wine. Use the same GPU and driver as the application.
In the application launch environment set `XS_VK_PIPELINE_CACHE=1` and
`XS_VK_PIPELINE_CACHE_PATH` to the same Windows path. Set
`XS_VK_PIPELINE_CACHE_READ_ONLY=1` there to load the prepared file without
writing back pipelines compiled during the application run.

To select compute PSOs that the title actually requests, run it once with
`XS_CORPUS_DIR` set to a Windows path. The capture writes `used-compute.jsonl`
alongside the root signature and shader
blobs. It records the first demand for each PSO, including requests that time
out while shader compilation continues. Speculative precompilation does
not add records. Keep capture off when measuring frame times.

```sh
python3 tools/xs-replay/prewarm-used-compute.py \
    --wine "$wine_build/wine" --warmer "$scene/warm-compute.exe" \
    --cache "$scene/wine-pipelines.cache" "$scene/used-compute-corpus"
```

The script de-duplicates the recorded compute PSOs and replays their node
mask and flags. Repeat `--only SHA256_PREFIX` to warm a selected group before
processing the full capture. Run it on the target GPU and driver with the same Wine
configuration as the game.

The same `XS_CORPUS_DIR` capture writes `used-pso.jsonl` at the first request
to compile a compute or mesh pipeline. This can happen on a preload worker.
`frame` is the current present counter and `world` is the current loading level.
Neither indicates that a draw completed. Each record points at the shader
blobs, the root signature and, for mesh, a `state/<sha256>.bin` graphics
description. The helper skips mesh pipelines with input layouts marked
`replay:false`. Build `warm-observed.c` with the same Wine headers and
configuration as the game.

```sh
x86_64-w64-mingw32-gcc -D_UCRT -D__WINESRC__ -D__WINE_PE_BUILD \
    -mlong-double-64 -mcx16 -I"$wine_build/include" -I"$wine_src/include" \
    -I"$wine_src/include/msvcrt" -I"$wine_src/dlls/d3d12_xs" \
    "$wine_src/tools/xs-replay/warm-observed.c" -lucrtbase -o "$scene/warm-observed.exe"

python3 tools/xs-replay/prewarm-observed.py \
    --wine "$wine_build/wine" --warmer "$scene/warm-observed.exe" \
    --driver-cache --world-only "$scene/used-pso-corpus"
```

`--world-only` selects requests made at level 2, after the game entered the
world. This includes background work still queued when loading ended.
Omit it for a full capture or an older manifest
without loading levels. The helper builds pipelines without executing draws
or dispatches. It cannot prepare combinations absent from the capture.

`--driver-cache` inherits the driver's per-entry disk cache settings. Use the
same GPU, driver, translator settings, `XS_SHADER_CACHE_DIR` and driver cache
directory as the game. A successful build establishes pipeline readiness in
the helper. Check subsequent live compile times to verify disk cache reuse.

An opt-in in-process trial can prepare late mesh pipelines while loading.
Capture a representative route with the current XS build, then run

```sh
python3 tools/xs-replay/prewarm-observed.py --world-only \
    --mesh-plan "$scene/late-mesh.bin" "$scene/used-pso-corpus"
export XS_MESH_PRELOAD_PATH="Z:$scene/late-mesh.bin"
```

To cover several routes, pass their capture directories together as the
last arguments to `--mesh-plan`. The tool applies the same filters to each
directory in order. It retains the first copy of each unique combination
of root signature bytes, shader bytes and fixed graphics state.

If background compilation continued into gameplay, add
`--exclude-loading "$scene/warm-corpus"` alongside `--world-only` and
`--mesh-plan`. Use a matching run in which the precompile queue drained
during loading. The packer removes combinations observed at level 0 or 1
in that run before applying the plan limits. Repeat the option for more
warm runs. Each exclusion assumes that the game will request the same
pipeline during loading again. The capture records requests and cannot
confirm that compilation finished successfully.

Use an absolute path and an unused output name. The plan holds **local
guest shader and root signature bytes**. Keep it private, outside source
and deployment trees, and only use data from your own trusted capture.
The tool requires the manifest's `preload` field. It packs up to 256
eligible unmasked mesh records within 16 MiB. It leaves out amplification
stages, input layouts and implicit coverage variants. No Wine process runs
when packing. A digest detects accidental file corruption.

On the next launch with precompile workers enabled, creating an identical
root during loading schedules those jobs. A later guest request on that
same root can reuse a finished pipeline if both shader containers and the
complete fixed state match, excluding ABI padding. A late root, incomplete
job, failed compile or mismatch follows the ordinary path. With
`XS_VARIANT_TRACE=1` check `MESH_PLAN queued`, `ready` and `hit` separately.
Remove `XS_MESH_PRELOAD_PATH` to disable the trial.

For the optional application cache replace `--driver-cache` with
`--cache "$scene/wine-pipelines.cache"`. Launch the game with
`XS_VK_PIPELINE_CACHE=1` and `XS_VK_PIPELINE_CACHE_PATH` pointing at that file.
`--tag ef64f7ce` selects shaders by container bytes 4–7, the `h0=` value in
`PSO_SLOW`. Repeat the option to select several tags.

### Rendering performance trials

| Environment | Scope | Frame log counter |
| --- | --- | --- |
| `XS_RAW_SWEEP_ASYNC=1` | Scan raw texture descriptors on a worker and retire eligible copies at present. | `sweep_scan`, `sweep`, `sweep_desc_wait` |
| `XS_GFX_ROOT_DEDUP=1` | Skip duplicate host graphics root writes after resolving and recording the guest root arguments. | `gfx_root_skip` |
| `XS_GPU_DETILE=1` | Detile fully readable mip zero on the direct queue for eligible single-slice 2D textures with non-XOR layouts and 4-, 8- or 16-byte elements. Other uploads use the CPU. | `up_tex_gpu`, `up_tex` |
| `XS_WIDE_BUFFER_SRV=1` | Let indexed four-dword compute loads read complete aligned rows through a shared 16-byte texel view of structured buffers. Requires the matching host backend. | `VK_FORMAT_R32G32B32A32_UINT` buffer views and the compute corpus shader option |
| `XS_RAW_WINDOW_SRV=1` | Share 256 KiB texel views of eligible fully backed buffers on Vulkan heaps with robust texel reads. Formatted loads and indexed raw loads that already read slot metadata preserve the original bounds. Combine with `XS_WIDE_BUFFER_SRV=1` for aligned four-dword compute reads through a wide view. Exact primary views also serve transient uploads, offset-only raw loads and descriptor copies. | `VK_FORMAT_R32_UINT` and `VK_FORMAT_R32G32B32A32_UINT` window views and bit 20 of the shader corpus options |
| `XS_RAW_WINDOW_VECTOR_META=1` | Fetch a raw window and its exact bounds together through a 16-byte texel view of the metadata buffer. Requires `XS_RAW_WINDOW_SRV=1` and host support for the vector view. | `VK_FORMAT_R32G32B32A32_UINT` metadata view and bit 19 of the shader corpus options |
| `XS_BUFFER_EXEC_GUARD=1` | Guard grouped scalar SRV fetches in ordinary and batched compute shaders with guest EXEC. Three consecutive indexed four-dword SRV reads followed by at least eight lane-local float instructions can share one guard for the reads and arithmetic, including with wide SRVs. Inactive lanes retain their previous registers. The option remains opt-in because software timings depend on mask density. | The compute corpus records bit 23 of the shader options |
| `XS_STAGE_PRIVATE_WATCH=1` | Reuse unchanged portions of large transient buffer comparisons on watched private allocations. Missing proof falls back to checking all bytes. Actual copies still cover the whole readable range. | With `XS_WATCH_TIMING=1`, `STAGE_PRIVATE` samples each thread's cumulative comparisons, successful queries, eligible bytes and bytes read for comparison. |
| `XS_STATIC_PRIVATE_WATCH=1` | Update eligible private, typed and structured bindless buffer mirrors through the same dirty-page pass as placed GPU buffers. | `STATIC_PRIVATE_WATCH`, `STATIC_VIEW_UPLOAD` with `XS_WATCH_TIMING=1` |
| `XS_STATIC_PHYSICAL_WATCH=1` | Reuse static buffer and inactive linear plane uploads while their layout and the write protection of every physical alias still hold. Enabled by default on supported GameOS hosts. Set to `0` to compare all readable bytes on every scan. | `XS_WATCH_TIMING=1` samples `STATIC_VIEW_UPLOAD` bytes compared and reused. Use `all` for every scan. `STATIC_WIDE` records the size and initial tracking mode of views over 2 MiB. `LINEAR_UPLOAD_REUSE` samples whole planes that avoided a scan every 100 presents. |
| `XS_SPARSE_SCATTER=1` | Apply fragmented CPU writes to shared physical buffer backing in a masked compute dispatch per bank and batch. Requires `XS_SPARSE_BUFFERS=1` and host texel views spanning the bank. | `Scattered … upload runs` with `WINEDEBUG=+d3d12_xs` |
| `XS_WATCH_SCATTER=1` | Dispatch watched buffer uploads from fenced staging on graphics and compute queues when at least 256 ranges fit one pair of views. The matching backend handles 64–512 byte multiples of 64 at 16-byte alignment with four words per lane. The scalar path handles 64- and 128-byte ranges aligned to four bytes. Other ranges use ordinary copies. | `WATCH_SCATTER` with `XS_WATCH_TRAFFIC=1` |
| `VKD3D_CONFIG=indirect_buffer_copies` | Exercise Vulkan device addresses and indirect copies during placed-buffer initialization. Eligible non-overlapping ranges of up to 64 KiB use one copy per group of 16–64 ranges on a supported queue. Other ranges use the existing zero fills. | `Zeroed … buffer ranges with one indirect copy` with `VKD3D_DEBUG=trace` |
| `XS_VOLATILE_BUFFER_CLEAR=1` | Replace eligible batches of the archived `CS_ZeroOperation` shader with indirect copies from device-local zero storage. Requires `XS_COMPUTE_BATCH=1` and `VKD3D_CONFIG=indirect_buffer_copies`. A submission checks the current 8-byte UINT storage view and the full clear extent. Other batches retain the compute dispatch. | `Prepared … volatile buffer clears` with `WINEDEBUG=+d3d12_xs` |
| `XS_FUSE_INDIRECT_INITIALIZER=1` | Fuse single-record indirect argument clamping and the exact archived `CS_BatchCullInitArgs_1a720ef8_Wrapped` initializer for paged UAVs. The helper uses the GPU's current storage view. Views above 32 KiB and strides outside 16–1,024 bytes in 16-byte multiples use the original dispatch with normalized arguments. | `Recorded bounded indirect initializer` with `WINEDEBUG=+d3d12_xs` |
| `XS_COALESCE_ORDER_POINTS=1` | Let the shared host queue batch deferred lists, signals and label writes within `XS_COALESCE_MS` (4 ms by default). Present drains its dependencies. | `FRAME_T uploads`, `sig_held`, and `still` |

On capable hosts the default for raw and structured buffers is a mutable
storage buffer descriptor. `XS_SSBO_BUF_SRV=0` disables that path, including
its root and UAV variants. `XS_SSBO_ROOT_SRV=0` or `XS_SSBO_BUF_UAV=0` can
disable the corresponding variant individually. Rebinding unique raw texel
views at draw frequency can exhaust driver objects. Use the software fixture
above to test that failure. `XS_RAW_WINDOW_SRV=1` requests shared raw windows
only on the texel buffer path.

The following options default to enabled and accept `=0` to disable them.
`XS_WIDE_BUFFER_SRV`, `XS_RAW_WINDOW_VECTOR_META`,
`XS_BUFFER_EXEC_GUARD`, `XS_STATIC_PRIVATE_WATCH`, `XS_WATCH_SCATTER`,
`XS_VOLATILE_BUFFER_CLEAR`, `XS_FUSE_INDIRECT_INITIALIZER`,
`XS_COALESCE_ORDER_POINTS`, and outside this table `XS_BATCH_WATCH`,
`XS_COMPACT_PLACED_BUFFERS`, `XS_COMPUTE_BATCH`, `XS_EI_BATCH`, `XS_EI_MERGE`
and `XS_DIRECT_PRESENT`. Any other value keeps a switch on. The remaining rows
stay opt-in with `=1`. `XS_SPARSE_BUFFERS` removed the device in the title.

Use independent runs with each switch toggled and a shared warmed cache to
compare upload and present time, frame-time percentiles and captured output.
The [backport validation record](victory-backport-validation.md) lists the
verified coverage and outstanding rollout gates.

On supported backends, static structured and R16 buffer views can share an
upload mirror for a readable 4 KiB guest page once several views use it.
Each descriptor retains its original byte range. Set `XS_STATIC_UPLOAD_WINDOWS=0`
to compare against individual mirrors. Sparse backing, where available and
enabled, takes precedence.

The private watch trial needs Linux asynchronous write watch in the matching
Unix NTDLL. `XS_AUDIT_STATIC_PRIVATE_WATCH=1` also compares views that the dirty
pass skipped every 50th world frame. `raced` counts changed views whose
write-watch bit was set by the time of the audit. `missed` counts changes with
no such bit. Keep this audit off when measuring throughput.

The sparse scatter trial uses fenced upload memory for patch records and
preserves GPU-written bytes within a partially patched word. Small batches
and longer runs use buffer copies. Software fixtures cover alias visibility
and mixed copy and compute batches. Hardware frame time still needs a
matched title run on an isolated test GPU.

Run `xs-descriptor-watch --paged-timing` with `XS_COALESCE_MS=0` to check
page retirement. After the measured lists have completed, the fixture
simulates a newer reader by advancing one page's GPU epoch. Refreshing
its frame through a descriptor copy must preserve that epoch. The test
then advances past it, fills the pool, and checks that the original views
are republished when their page is mapped again. Use virtual heaps for
software drivers that cannot allocate the full 1,048,320 descriptors.

Run `xs-descriptor-watch --watch-masks` with `XS_COALESCE_MS=0` to check
all 128 slots in a watched page. Each submission makes one inline buffer
view valid by clearing a single bit in the upper half of its record. The
final submission changes only addresses and checks every slot again.

Run `xs-descriptor-watch --paged-staged-share` with `XS_COALESCE_MS=0`
and `XS_DESC_WATCH_SCAN_UNMAPPED=1`. The unbound heap covers 64 scattered
pages. Four views at two bases have overlapping prefixes and different
lengths. Each submission rewrites the data and moves the views. After
each fence the test checks the slot addresses and the complete mirror
contents. Repeat with `XS_DESC_PAR_SCAN=0` for a serial control. Software
drivers with smaller descriptor sets can use `VKD3D_CONFIG=virtual_heaps`.

Run `xs-descriptor-watch --paged-scattered` with `XS_COALESCE_MS=0` to
check publication across disjoint heap ranges. The final submission dirties
seven 4 KiB blocks. Splitting the list every two blocks would separate both
halves of two descriptor pages, including the last page. Repeat with
`XS_DESC_PAR_SCAN=0` to compare with serial publication.

Run `xs-descriptor-watch --paged-metadata` with `XS_COALESCE_MS=0` to check
the GPU stride and record-count tables after each fence. Twelve API writers
update paged slots after Close while the test also changes dense and sparse
parts of the guest heap. Repeat with `XS_DESC_PAR_SCAN=0` for serial scans.
On software drivers whose Vulkan set cannot hold the full XS heap, use
`VKD3D_CONFIG=virtual_heaps` for this buffer readback test. It checks metadata
publication independently of shader-visible Vulkan descriptor set updates.

Run `xs-descriptor-watch --remap-wide` to check a 10 MiB page mapping across
a 16 MiB index boundary with 2,048 unrelated resources. The fixture checks
both ends, two skipped pages, and the next mapped range using dirty flags and
fenced buffer reads. Use `--remap` for short spans or `--remap-fallback` to
exercise the full scan with incomplete indexes.

Run `xs-descriptor-watch --placed-publish-churn` with `XS_COALESCE_MS=0`
to check write-watch ordering across membership changes. Each submit adds
1–32 overlapping buffers in a different address order, writes all 2048
original buffers after Close and checks each result through a fenced GPU
copy before releasing the aliases.

Run `xs-descriptor-watch --placed-publish-dense` with `XS_COALESCE_MS=0`
to exercise concurrent buffer uploads and descriptor scans. After Close,
each submit changes every word of 144 page-sized buffers and redirects a
descriptor on each of 144 heap pages. A GPU copy followed by a fence checks
every buffer byte. The test also checks each descriptor's resolved host
address. Repeat with `XS_WATCH_PARALLEL=0` for the serial path.

Run `xs-descriptor-watch --upload-idle-slot` with `XS_COALESCE_MS=0`.
An idle slot should skip the fence wait until the first changed bytes.
The test then blocks allocator reset after write watch was consumed, first
for one range and then for 128 disjoint pages. It rewrites the endpoints
of alternating ranges before retry and checks the entire fenced readback,
including unchanged GPU data. Repeat with `XS_WATCH_PARALLEL=0` for the
serial path.

Run `xs-descriptor-watch --upload-watch-chunks` with `XS_COALESCE_MS=0`
and `XS_NO_UAV_WW` unset. It alternates dense and sparse writes after
Close across 513 separate 64 KiB allocations, including a final chunk
with just one interval. All 26 fenced readbacks must match the CPU writes
and preserve the untouched GPU seed. Repeat with `XS_WATCH_PARALLEL=0`
for the serial path.

Run `xs-descriptor-watch --upload-fullscan-batch-wide` with
`XS_COALESCE_MS=0 XS_NO_UAV_WW=1` to exercise large placed buffers without
a write watch. The fixture seeds five 6 MiB buffers on the GPU. It writes
guest data after Close, crosses 2 MiB layout and 4 MiB upload boundaries,
and leaves 24 inaccessible pages in one buffer and a guard page in another.
Each of 26 fenced readbacks checks every byte, including the GPU seed between
changed cache lines. Repeat with `XS_WATCH_PARALLEL=0` for the serial path.

Run `xs-descriptor-watch --upload-fullscan-rearm` with write watch enabled.
It creates sixteen large views with an initially absent tail. Once the GPU
has seeded their contents, both reservations become readable. The test
clears the dirty bits before the retry and checks the full fenced readback
after the initial comparison and subsequent ordinary writes.

Run `xs-descriptor-watch --upload-fullscan-dense` with `XS_COALESCE_MS=0`
and write watch enabled to test a 144 MiB batch of 96 rearmed buffers.
It writes more than one worker can snapshot and checks the GPU seed between
dirty runs. A simulated shadow merge before first upload must cause a
single additional zero line to be copied. Repeat with `XS_WATCH_PARALLEL=0`
for the serial path. Allow space for both the CPU and GPU copies.

Run `xs-native-srv-parity --scan-layout` to check bounded scan results on
ordinary memory, including empty and partial results, guards, decommit,
recommit and layout invalidation across a 2 MiB boundary. A short slice
array must leave the entire affected range unproved and return its slots
to the batch.

Run `xs-descriptor-watch --upload-fullscan-split` to exercise the scan
through adjacent reservations. It resets write watch and notifies a
single word before repeated submissions, changes data in both reservations
and checks every byte after the GPU fence. A guarded page must stay
guarded, and a neighboring inaccessible page becomes writable and then
inaccessible again.

Run `xs-descriptor-watch --upload-fullscan-physical` with
`XS_COALESCE_MS=0` and `XS_NO_UAV_WW` unset to exercise the same size
buffers with two aliases of native 64 KiB physical pages. The fixture
arms physical tracking before each pass. The upload path can only inspect
existing protection. After Close the fixture writes through the second
alias outside the notified range. It also remaps pages, hides and restores
a 4 KiB subrange and invalidates a shadow without changing guest memory.
Fenced readbacks check all bytes, including untouched GPU data. This test
requires physical write tracking and the default non-sparse buffer path.

Run `xs-descriptor-watch --placed-storage` to check storage writes with a
cached watch plan. It clears the write watch on a two-page buffer to simulate
writes through an alias, then presents a storage event overlapping its first
word. Fenced copies check both pages and a separate ordinary CPU write on
each submit. Events cover 1, 17 or 129 buffers without changing the layout.
`--placed-storage-residency` combines those events with a changing tail and
eight disjoint views that alternate between readable and inaccessible. Each
view must retain its GPU data while hidden and publish the new bytes when
it reopens, even when the ordinary write watch has already been reset.
`--placed-storage-partial` leaves the first page readable in alternating
views. It checks that a returning second page reaches the GPU even as
the buffer stays in the active watch set.
`--placed-storage-wrap` repeats this test with 64 complete watch groups
and a partial group. On alternate submits, it clears the first buffer's
write watch too and notifies both ends of the array. Fenced readback checks
that groups sharing a mask bit still refresh independently.
`--placed-storage-overflow` places the only notification for the last
buffer just before and just after the old and current event limits.
It checks both pages after the fence with a clean write watch, then
repeats ordinary submissions to check recovery.

Use `--placed-interleaved-residency-churn` to change page accessibility
while adding and removing 129 aliases across two watch groups. The fenced
readback checks both ends of the original allocation after reopening.
`--placed-snapshot-retire-cache` checks that all surviving resources point
back to their slots after a release during a borrowed scan.

Run `xs-descriptor-watch --placed-zero-init` with both indirect-copy settings
to check initialization. The fixture fills the host backing with nonzero
bytes before the first XS submission, then checks every byte after zeroing
and late guest writes. `XS_COMPACT_PLACED_BUFFERS=1` exercises distinct
suballocations of the same heap. The final buffer exercises the partial
dword fallback.

Build `xs-volatile-buffer-clear.c` with the same headers as the XS DLL. Pass the
exact `CS_ZeroOperation` container, its root-signature blob, and a whitespace
separated schedule with one row per dispatch. The columns are event, contiguous
run, group counts X/Y/Z, the two root constants, and the captured table base.
Append `late` to alternate two views of different placed allocations after
recording, including a view too short for transfer substitution. The test
checks both full readbacks on every execution. Run with the trial enabled and
disabled on the software runner.

Run the watch layout fixture without arguments to check both retained plans
and VirtualQuery results. It changes unrelated protections between backwards
queries, restores a boundary page, wraps the layout journal after decommit,
and replaces an allocation at the same address. Query time is informational.

```sh
x86_64-w64-mingw32-gcc -O2 -Wall -idirafter include \
    -o "$scene/xs-watch-layout.exe" tools/xs-replay/xs-watch-layout.c
env -u DISPLAY WINE_GAMEOS=1 WINEPREFIX="$test_prefix" \
    "$wine_build/wine" "$scene/xs-watch-layout.exe"
```

The readback publication fixture checks delayed copies across two and three
layout regions, including same-address replacement, decommit, reset,
protection changes, row padding and write watch. A 4 MiB unaligned copy must
survive an unrelated protection change and reject decommit and recommit in
any of its three regions. Packed copies also check the 32 KiB streaming
threshold, unaligned addresses, adjacent bytes and exact dirty pages.
Run it against the matching Unix NTDLL.

```sh
x86_64-w64-mingw32-gcc -O2 -Wall -idirafter include \
    -o "$scene/readback-publication.exe" tools/xs-replay/readback-publication.c
env -u DISPLAY WINE_GAMEOS=1 WINEPREFIX="$test_prefix" \
    "$wine_build/wine" "$scene/readback-publication.exe"
```

Build the private watch fixture from the Wine source directory. Use an isolated
test prefix with the same Wine build as the title run.

```sh
x86_64-w64-mingw32-gcc -O2 -Wall -idirafter include \
    -o "$scene/private-watch-parity.exe" tools/xs-replay/private-watch-parity.c
env -u DISPLAY WINE_GAMEOS=1 WINEPREFIX="$test_prefix" \
    "$wine_build/wine" "$scene/private-watch-parity.exe"
```

The GPU fixture records copies from two overlapping typed views, then changes
the guest bytes before submitting. It reads both views back after the queue
fence. Run it with both watch modes using the matching `d3d12_xs.dll`.

```sh
x86_64-w64-mingw32-gcc -O2 -Wall -I dlls/d3d12_xs -I "$wine_build/include" \
    -I include -I libs/vkd3d/include/vulkan \
    -o "$scene/static-upload-gpu-parity.exe" tools/xs-replay/static-upload-gpu-parity.c
for watch in 0 1; do
    env -u DISPLAY WINE_GAMEOS=1 WINEPREFIX="$test_prefix" XS_STATIC_PRIVATE_WATCH="$watch" \
        "$wine_build/wine" "$scene/static-upload-gpu-parity.exe"
done
```

Use `private-watch-parity.exe --epochs` to check layout changes, including
replacement without a CPU write and reuse of the counters for large ranges.
Pass `--large-private` to `static-upload-gpu-parity.exe` with both watch
modes. Its unaligned 4 MiB view spans three layout regions. It checks a
page update after Close and a subsequent recommit without a store. With
private watch enabled and audit modes off it also requires a page refresh.

Run `--mixed-private` with both watch modes to exercise the cached placed
array alongside those views. The test adds a third view after a warm
scan and checks fenced readback through a swap-delete, a cold rebuild
and reuse. It checks private view order when the snapshot is borrowed.

Pass `--raw-keys` to `static-upload-gpu-parity.exe` to test the exact raw
view cache with the default stable typed SRVs. It creates 128 widths at
one address and 128 more addresses on the same page, then requests each
view again in reverse order. It checks resource identity, hash links and
bucket distribution independently of GPU timing.

Pass `--physical` to check 4,100 overlapping 32 KiB views and eight 96 KiB
views against fenced GPU readback over 24 submissions. This exercises the parallel scan and
its short final batch. It alternates writes through two aliases, rebinds
both reader and writer mappings after Close, and includes clean passes
and a whole-buffer rewrite. A protected tile leaves one view partly
readable and four unreadable for three submissions. The test checks
that the prefix stays current and the hidden bytes catch up when
access returns. Writes through the other alias after Close also touch
the first and third tiles of a wide view after a long clean streak.
Every view is compared on every pass.

Use `--physical-growth` to add views between submissions. The active
list grows from 200 to 201, 239, 365, 4,104, 4,105, 4,107 and 4,108
views. This exercises both snapshot reallocations and appends that fit
in the existing allocation. The test checks every active view at each
of 24 fences, including alias rewrites and changes in readability.

Use `--physical-regions` on a host with kernel write watch and 4 KiB
pages. Eight overlapping inline buffer descriptors each cover 8 MiB
plus one page. They cross both the layout stamp and physical mirror
query limits. The first tile has a read-only alias. The test checks that
later tiles still enroll and that writes through the writable alias reach
both ends of the view after Close. It also checks a remap, full rewrites,
a protection hole and restoration.
During the hole only the readable prefix may change. Repeat with
`XS_STATIC_PHYSICAL_WATCH=0` for the whole-view comparison path.

Use `--physical-compare` to cover every frame with a read-only alias.
The collector must compare every readable byte on each submission, but
can still update the upload mirror in 64 KiB pieces. If the host lacks
physical mirror queries, the whole-view fallback remains in use.
With `XS_WATCH_TIMING=all`, `STATIC_VIEW_UPLOAD` reports compared bytes
in `bytes`, bytes skipped under valid write stamps in `reused`, and the
subset of compared bytes written to the host upload mirror in `copied`.
These counters do not measure traffic on the PCIe bus.

On a host with kernel write watch and 4 KiB pages, pass
`--physical-mirrors` to extend this test to 36 submissions. It locates
views that actually enrolled, including both parts of a wide view, changes
their contents through the second mapping after Close, and verifies all
4,108 views at the fence. The
corresponding `physical-write-watch-parity --physical-mirrors` test
checks invalidation, write-watch resets, alias and protection changes,
and file and server writes into protected pages. Run both with physical
tracking enabled. Each piece of at most 64 KiB needs a current content
stamp and a valid layout before reuse. Views larger than 2 MiB track
layout in smaller regions. Pieces that lose protection are compared or
copied on each scan until stable. Missing proofs always require a byte
check. The typed upload audit keeps the whole-view checksum path.
Use `XS_STATIC_PHYSICAL_WATCH=0` with `--physical` to check that path.
Use the GameOS physical page implementation with sparse buffers disabled.

The same physical mirror test checks ordinary disjoint write-watch
intervals. It writes one page in each interval and one in the gap,
before enrolling the intervals or after several clean collections.
Rearming the very same frames must not hide either write. Neither
collection may consume the pending write in the gap.

After parallel collection, the runtime can protect all the physical
tiles of a settled interval. It still needs a subsequent clean kernel
query before reusing that result. A busy VM, a journal owner, an
unsupported alias, a missing tile or a changed generation leaves the
ordinary query in charge. The cache keeps no references to guest
storage and never resets an intervening range.

`uav-dword-upload-parity.c` writes one dword of a placed UAV buffer on the host
GPU only, then changes a neighbouring dword in title memory. The next
submission must upload the CPU dword and keep the GPU dword: the upload diff
compares title memory with a shadow that never sees GPU writes, so a 64-byte
block upload put stale title bytes over the GPU's value.
`XS_UAV_DWORD_UPLOAD=0` restores block uploads and shows the clobber. Build it
like the fixture above. The software runner's native-only `wined3d` override
refuses a Wine-builtin PE, so pass a test copy whose DOS-stub builtin marker is
changed, and the current `ntdll.so` through `XS_FIXTURE_NTDLL`.

The detile parity fixture stages a guest-swizzled texture through the ordinary
upload queue and compares each payload byte of the GPU readback with the
original linear texture. Build it against the same Wine tree as the DLLs.
The arguments are the numeric DXGI format, the guest layout, and whether to
expect GPU detiling. Use `--resident-mips` to update mip one in both slices
of 16 texture arrays while mip zero is inaccessible. The fixture checks
all ten subresources per texture across loss and restoration of CPU access.

Use `--raw-tail` with CPU detiling to alternate writes to the base level
and the last mip of each array slice. Several levels share a single tiled
source span. The fixture checks every row on every pass and verifies that
a base-only rewrite stages just the base level after warmup. Build both
`xg_xs` and `d3d12_xs` from the tree under test. Use `--raw-tail-batch`
to repeat this check with 128 arrays. The 1,280 subresources cross both
CPU packing and host copy batch boundaries, including a split within an array.
Use `--raw-tail-stream` to submit 311 arrays after storage notifications.
This puts 3,110 subresources through five CPU batches. It checks every
row after repeated buffer reuse and after revoking and restoring access to
the first array. The list stays unchanged across submissions.

Use `--raw-first-refresh` with CPU detiling to force a refresh of unchanged
raw texture arrays immediately after the initial upload. It must reserve
and transfer zero bytes. The fixture then edits one texel per slice and
checks every mip after each submission, including loss and restoration
of CPU access.

Use `--stream-recheck` to alternate stream notifications and ordinary
uploads on a five-mip tiled texture. A notification changes a texel outside
the sampled bytes, an ordinary upload restores it, and a second notification
repeats the change. The fenced readback must reflect each update. A subsequent
all-zero mapping must preserve the previous image until data arrives.
The test also checks every mip after losing and restoring CPU access.

Run `detile-parity --linear-planes-physical` on a GameOS host with kernel
write watch and sparse buffers disabled. It waits for the initial upload to
leave the three-second hot window, then checks two R8 images with three
CPU addresses each. It replaces a physical tile and writes through both
alternate addresses after Close. Every submission checks the fenced result,
including loss and restoration of CPU access. Repeat with
`XS_STATIC_PHYSICAL_WATCH=0` to exercise the full comparisons.

An inactive plane can skip a scan only after a full comparison confirmed
its current contents under protection. The mapping and every 64 KiB piece
must still be current. A write through any alias, a change to the mapping
or a pending refresh requires the normal scan. For sequential writes, Wine
restores access to adjoining protected frames in one operation. All affected
content stamps expire before access is restored. The ordinary write watch
continues to report only the pages that were written.

```sh
x86_64-w64-mingw32-gcc -O2 -I dlls/d3d12_xs -I "$wine_build/include" \
    -I include -I libs/vkd3d/include/vulkan \
    -o "$scene/detile-parity.exe" tools/xs-replay/detile-parity.c
# Check CPU row ranges and band snapshots against per-element offsets
# for both whole and partial tile widths. This test needs no GPU device.
"$wine_build/wine" "$scene/detile-parity.exe" --cpu-rows
XS_GPU_DETILE=1 "$wine_build/wine" "$scene/detile-parity.exe" 28 0x105 1
XS_GPU_DETILE=1 "$wine_build/wine" "$scene/detile-parity.exe" 28 0x119 0
XS_GPU_DETILE=1 XS_TEST_DETILE_RETRY=1 \
    "$wine_build/wine" "$scene/detile-parity.exe" 28 0x105 0
```

For the default raw mip promotion path, build `raw-sweep-parity.c` with
the matching private headers and set `XS_TEST_MIP_PUBLICATION=1`. Leave
`XS_TEXTURE_PUBLISH_HOLD` unset. The test creates a completed coarse mip
in static shader-visible slots, requests a finer image of the same tiled
allocation, and copies a pending descriptor. It guards part of the top mip
while another image in the same submission succeeds. Fenced readbacks check
both images and the subsequent retry. An overwrite must cancel its pending
swap. Run with `XS_RAW_SWEEP_ASYNC=0` and `=1`.

The default path requires a compatible read-only raw texture at the same
guest address with the same layout, extent, format and mip count, a smaller
host base mip, and a completed predecessor. It keeps the old native view
until the replacement base is resident and its submit epoch is GPU-safe.
The broader shape-based experiment below remains opt-in.

With `XS_TEST_DETACHED_UPLOAD=1`, the same fixture also keeps a freestanding
CPU descriptor after overwriting the last two shader-visible slots. A sweep
can then suspend refreshes of the read-only raw image while retaining its
backing. The test checks that a storage notification leaves the old GPU
pixels intact, remaps the guest allocation to a different physical page,
and copies the CPU descriptor back to a visible slot. It verifies the new
pixels by GPU readback and checks that the remaining CPU descriptor cannot
suspend an active image. Leave sweeps enabled and run both sweep modes.

With `XS_TEST_TEXTURE_PRESSURE=1`, the fixture puts the tail of a 1,024-image
dirty queue in the rotating cold scan. It checks the byte count before
present and reads back the last image. Then eight clean checks exhaust the
initial drain budget. The cold scan and late drain both see the next two
changes. Each image must be uploaded once, with valid layout transitions.

The fixture also changes an unsampled texel in each of 640 placed images
and reports a storage write. Limiting the queue to eight output slots must
leave 632 checks pending. The next submission must pick up every deferred
image. The test reads a deferred image back and compares all of its pixels.

`texture-publication-parity.c` checks the experimental compatible-texture
publication guard (`XS_TEXTURE_PUBLISH_HOLD=1`). A replacement immutable
texture records its upload epoch; the previous native view and its resource
stay in place while that copy is queued and all earlier submissions complete.
The test drives unsafe replacements through table binding and
`CopyDescriptorsSimple`, then changes one to ready and checks promotion through
the same token. Build it like the detile fixture and run with `0` for immediate
behavior or `0 --hold` for the guard. The lifecycle test does not replace
image-content validation or occupied-creation coverage.

Run the same fixture with `0 --revoke` to check a final texture release
without another descriptor table bind. It covers SRV and UAV copies, a
replacement in the same heap, and new guest bytes awaiting publication.
`0 --revoke-paged` also forces host page recycling before the release.
Use `VKD3D_CONFIG=virtual_heaps` for the large heap on software devices
whose native descriptor capacity is too small. The release must leave the
new owner intact and must not map the evicted page. In `DESC_DIAG`,
`revoked` counts cleared shader-visible slots and `unmapped` counts
discarded off-page entries since device creation. Neither counter includes
hidden source tokens or the separate raw image sweep.

Run `0 --parallel-revoke` to exercise eight concurrent descriptor publishers
on separate pages of one heap. The test forces owner hash collisions, then
releases every other resource while the workers keep copying live views.
It checks both heaps after each phase and after final release. Run
`0 --parallel-wrap` to cover all destination stripes and reuse the first
eight on pages assigned to another worker. Repeat with
`XS_DESC_STRIPE_LOCK=0` for the global locking path.

Run `0 --watch-moves` to rewrite 72 pages directly after closing a command
list. The test switches every slot between two owners, distributes the slots
over 128 textures, then repeats the same bytes. It submits the list after
each rewrite and waits for a fence before checking every owner and source
generation. Final release must clear the views and preserve the guest bytes.
Repeat with `XS_DESC_PAR_SCAN=0` to check the serial scan.

`xs-texture-srv-cache-parity.c` creates SRVs through the Scarlett device
and verifies the resulting host descriptors through fenced shader readback.
Its arguments are whether to expect cached views, the number of recording
threads from one to four, and an optional `--churn` to cycle through six
slice views or `--raw` to create the texture views by guest address. Build
it like the detile fixture and link with `-ld3d12` and `-ld3dcompiler`.

`texture-view-lifetime.c` checks the native view handles behind one
shader-visible slot. It alternates seven mip levels of SRVs and UAVs,
revisits them through prepared and ordinary writes, clears the slot and
releases the heap. Each distinct view stays alive until image release.
It also pauses a Vulkan update while the producer overwrites a transient
constant buffer slot 4,096 times. It checks that the original payload stays
valid and the replacement reaches the next update on small and grouped heaps.
Run with the same isolated software Vulkan setup as the checkpoint test.
Wake the descriptor worker on every write so the fixture can observe each
publication independently.
On a timeline device, `--timeline-failure` forces allocation of the first
queue timeline to fail. `--counter-failure` injects unsuccessful counter
reads after a real submission. The fixture copies a structured UAV to a
shader-visible heap, releases the CPU heap and both resources, and checks
that the separate counter buffer outlives its view. Both the counter and
the placed image must survive until queue completion can be verified.

```sh
x86_64-w64-mingw32-gcc -O2 -D_UCRT -D__WINESRC__ -D__WINE_PE_BUILD \
    -I"$build/include" -I"$src/include" -I"$src/include/msvcrt" \
    -I"$src/libs/vkd3d/include" -I"$src/libs/vkd3d/include/vulkan" \
    -o texture-view-lifetime.exe "$src/tools/xs-replay/texture-view-lifetime.c" -lucrt -luuid
VKD3D_DESC_WORKER_BATCH=1 "$build/wine" texture-view-lifetime.exe
```

The frame event fixture checks the requested display cadence at pipeline
depth three, independent event deadlines, timeouts, origin tokens, and
changing the interval. Use the same native XS DLL as the title run.

```sh
x86_64-w64-mingw32-gcc -O2 -Wall -o "$scene/frame-event-parity.exe" tools/xs-replay/frame-event-parity.c
env -u DISPLAY WINE_GAMEOS=1 WINEPREFIX="$test_prefix" \
    "$wine_build/wine" "$scene/frame-event-parity.exe"
```

For a native frame-rate benchmark above the title's 30 FPS cadence, create
a separate copy of the supported Scarlett executable with the desired rate.
The tool checks the original instruction regions before changing both
graphics settings readers and the simulation's minimum-step reader. It
accepts the matching startup copy and refuses to overwrite an existing
file. Use the printed `XS_FRAME_INTERVAL_US` value for Wine's frame-event
clock. This changes pacing and leaves throughput dependent on the work
each frame performs.

```sh
python3 tools/xs-replay/patch-title-frame-rate.py --fps 60 \
    "$source_exe" "$scene/game_scarlett_master.exe"
```

Keep the benchmark copy and its save separate from the ordinary launch.
Run native benchmarks only on a GPU isolated from the desktop. The
software frame event fixture accepts `--60hz` with
`XS_FRAME_INTERVAL_US=16667` to check the clock without starting the title.

### Check a moving interval against a frame budget

Select an inclusive range of `FRAME_T` numbers from one run. Verify movement
and the route separately. Set `XS_FRAME_CLOCK=1` during recording for exact
counter boundaries. It adds the existing start, end and frequency to each
timing line as `qpc=start..end@hz`. The usual one-decimal wall time cannot
distinguish 33.32 ms from 33.34 ms.

```sh
python3 tools/xs-replay/frame-budget.py "$log" --frames 850 1209 --fps 30 --check
```

The JSON includes every selected frame, including capture and compile stalls,
in its statistics. It checks each interval between PresentX calls and each
rolling group of 30 frames against one second at the selected 30 FPS target.
These are application timings. Scanout, image quality and GPU health need
separate checks. Without counter data, the report allows for rounding by
0.05 ms per frame and flags ambiguous deadlines. With `--check`, a missed
or ambiguous frame returns status 1. Incomplete ranges, duplicate frames,
multi-frame samples, non-world records and discontinuous clocks fail with
status 2. Use at least one full group of frames.

With `XS_FRAME_CLOCK=1`, add `--misses` to list each missed frame, its
duration in ticks, the excess time and the minimum frame rate for the range.
The comparison uses integer ticks before rounding. Combine with `--uploads`
for per-frame counters and `--queue-overlap` for submission IDs and coverage.
Concurrent submissions can overlap. Use the per-frame `timed_ms` union when
accounting for elapsed time. Timestamp intervals may include waits.

Add `--uploads` to compare upload work over the full interval, the slowest
one percent of frames by wall time and the worst rolling window. The report
includes mean and 95th percentile milliseconds, mean calls per frame and
mean staged MiB when all frames report volume. It joins split `FRAME_T2`
lines by frame number. Counters absent throughout the interval are omitted.
An unused counter in a particular frame contributes zero.

Set `XS_WATCH_TIMING=all` while recording to split `up_ww` into watch
collection (`ww_query`), precollected buffer diff and upload (`ww_buffer`)
and watched heap synchronization (`ww_desc`). This adds timer reads and
three counter updates per watch pass and keeps the sampled `WATCH_TIMING`
lines. Calls for these three counters count passes, including empty phases.
Serial fallback work and bookkeeping can remain outside the breakdown.
The times are nested within `uploads`. Counters can cross a present boundary
or overlap GPU execution, so their sum does not measure GPU idle time.

For diagnostic builds that also log `CPUZONE name start end` in the same
counter domain, add `--zone show` or another recorded name. The tool merges
overlapping spans before clipping them to each frame. Overlap measures
concurrency only. It cannot establish how much faster a frame would be
without that work.

Set `VKD3D_QUEUE_INTERVALS=1` and enable `warn+d3d12_xs` in Wine's debug
channels to record both sides of the upload path in one log. This enables
the frame clock and detailed watch counters. `CPUZONE XS_FT_UPLOADS` covers
each upload pass, with nested zones for phases of at least 50 microseconds.
The bundled backend records `VKCAL` calibration points and `VKSPAN` intervals
for command list batches. It timestamps the beginning and end of each
execute submission and checks an older fence on slot reuse. When a batch
starts with XS upload lists and continues with ordinary lists, it inserts
one more timestamp between them in the same submission. The probe adds
GPU commands, CPU work and log traffic. Leave it off for final FPS runs.

Use `--queue-overlap` to separate upload preparation that overlaps outstanding
submissions from time with no measured queue work. Both probes must cover
the same process, clock and entire interval. A queue needs graphics or
compute capability, 64-bit timestamps and calibrated clock support. A missed
slot, an unsupported execute path or a calibration failure stops tracing on
that queue and emits `VKSPAN_SKIP`. Normal submissions continue.

Turn on `VKD3D_QUEUE_INTERVALS=1` for the software
`xs-descriptor-watch.exe --queue-intervals` fixture to exercise a full
timestamp ring wrap, zero-plane presents and overlapping upload mirrors.
Check its log with `--frames 6 60 --queue-overlap --uploads`. The timer
results here verify the measurement path only.

```sh
python3 tools/xs-replay/frame-budget.py "$log" --frames 850 1209 --uploads --queue-overlap
python3 tools/xs-replay/check-queue-intervals.py
```

The report converts device timestamps between adjacent calibration points
using integer differences. A quiet queue can go seconds between samples.
When `VKCAL` records identify the same device, the reader uses the intervening
samples from its other queues, keeping each queue's original endpoints.
It rejects changes of device, inconsistent clock periods and ambiguous
sample order. Older logs use each queue's own samples.

The report requires a contiguous sequence from the start
of each queue, including an enqueue at or beyond the last frame boundary.
Results collected on slot reuse can leave several final frames uncovered.
Keep recording after the intended interval. A missing slot, an ambiguous
interruption in a record or an uncovered tail makes analysis fail.

With the same interval switch, XS emits a `PRESENT_QPC` record at the end
of each PresentX call. `--queue-overlap` adds `present_ms` if these records
are available. It requires one complete call per selected frame. The
`call` interval includes the following synchronous sections when used.

* `submit_lock` covers entry into the submission lock for the final drain.
* `drain` covers scheduling held work through release of that lock.
* `swap` covers the copy path's swapchain call and surrounding frame
  generation and source tracking.
* `inflight` covers checking or waiting for the frame limit fence.

The report gives means per frame. `timed` overlaps GPU timestamps,
`uncovered` lies outside all tracked pending submissions, and
`uncovered_upload` is the part of `uncovered` inside a CPU upload.
Each is part of `total`. The unlabelled remainder includes time with
submissions pending between GPU intervals. These overlaps describe
concurrency. They cannot establish how much faster a frame could run.
Sections on another thread, such as asynchronous swapchain calls, are
outside these synchronous measurements. Older logs omit `present_ms`.

Newer interval logs also record the QPC tick when `vkQueueSubmit`
returns. `submit_ms` partitions the union of host submit calls across
queues into `timed`, `pending_only` and `uncovered` using the same frame
boundaries. GPU execution can finish before the driver returns. The
`pending_only_in_submit_ms` field on a missed frame measures time in
the driver with pending work and no measured GPU execution. It includes
overlaps with other queues and can include CPU preemption. The report
omits these fields on older logs without return ticks.

Four mean durations partition the frame. `timed_ms` is the union of measured
device intervals. `timed_over_budget` counts application frame intervals where
that union alone exceeds the deadline. `pending_only_ms` covers submitted work outside that
union. `uncovered_upload_ms` and `uncovered_other_ms` divide the remaining
time. `upload_zone_ms` includes the overlapping portion. Nested phases can
overlap one another and omit short spans. The count
`late_without_uncovered_upload` subtracts only the uncovered upload time
from each recorded frame with all other timings fixed. It is an arithmetic
check on the proposed saving. The queue marks can include waits and omit
other work on the device. Inspect calibration brackets, clock corrections
and actual frame times in a matched run before attributing a speedup.

To rank upload work by the deadlines it could affect, inspect
`deadline_excess_ms` in each cohort. `total` sums each frame's time beyond
its budget in milliseconds. `uncovered_upload` caps the saving in each
frame at that frame's excess before summing. `uncovered_phases` applies
the same cap to each phase independently and lists the largest first.
`unclassified` covers gaps in the phase labels, including short spans.
Overlapping phases can cover the same miss, so their values cannot be
added. On tagged logs, `uncovered_and_prefix_only` applies the cap once
to the combined CPU and exclusive GPU upload time. These estimates hold
the remaining work fixed. A large value warrants a matched timing test.

New logs include `tagged_uploads` for lists marked by the XS upload
pre-barrier. Copy lists and alternate barrier paths can be unmarked.
`prefix_ms` measures the union of those leading intervals across queues.
It includes barriers and time waiting on earlier work. `prefix_only_ms`
excludes any overlap with the rest of the measured lists, so it sums with
`other_timed_ms` to `timed_ms`. `other_timed_over_budget` counts intervals
where measured device time outside the leading uploads alone exceeds the
deadline. These counts clip work to each application interval. A submission
can span several intervals or carry work from an earlier frame.
`late_without_uncovered_and_prefix_only` subtracts exclusive upload time
and uncovered CPU upload time from each frame, retaining pending time and
other gaps. This calculation holds the remaining work fixed. GPU
stages may overlap the marker and removing work can change the schedule.
A tagged list after an ordinary list, inconsistent formats or a boundary
outside its batch invalidates the breakdown. Legacy logs omit this section.

Run the host-side queue dependency test from the Wine source root. It
checks interleaved graphics and compute submissions with independent
fence counters, including when a queue's own upload has a larger number
than a newer upload on its peer. It also checks label waits and repeated
waits covered by an earlier submission.

```sh
cc -std=c99 -O2 -Wall -Wextra -I dlls/d3d12_xs tools/xs-replay/queue-sync.c -o "$scene/queue-sync"
"$scene/queue-sync"
```

The queue coalescing fixture holds a producer behind a CPU fence, queues a
dependent copy on another Scarlett queue, then releases the producer. It
checks both the GPU readback and the CPU-visible label. Run both scheduler
modes using the matching XS DLL.

```sh
x86_64-w64-mingw32-gcc -O2 -Wall -I dlls/d3d12_xs -I "$wine_build/include" \
    -I include -I libs/vkd3d/include -I libs/vkd3d/include/vulkan \
    -o "$scene/queue-coalesce-parity.exe" tools/xs-replay/queue-coalesce-parity.c
for batch in 0 1; do
    env -u DISPLAY WINE_GAMEOS=1 WINEPREFIX="$test_prefix" XS_COALESCE_ORDER_POINTS="$batch" \
        "$wine_build/wine" "$scene/queue-coalesce-parity.exe"
done
```

Run the same executable with `--release-pending` and each of
`XS_MULTI_QUEUE=0` and `XS_MULTI_QUEUE=1`. The test holds the host queue
behind a CPU gate, releases the guest queue and device, then opens the gate.
The host fence must complete and the shared or dedicated worker must exit.
Use `--fence-set` to exercise ANY and ALL with distinct completion values.

Run `--aged-producer` and `--aged-chain` with `XS_COALESCE_MS=2`,
`XS_COALESCE_ORDER_POINTS=1` and `XS_HOLD_MAX_MS=25`. Both tests hold
submission until the consumer and producer have aged together. The first
must read the producer's bytes without forcing a wait. The second requires
one timeout to release the producer, then checks the dependent copy and
rejects any additional forced wait.

### Experimental linear texture readback

`XS_LINEAR_READBACK=1` publishes private, linear, single-mip, single-layer
2D placed images after a transition from a writable state. A same-state UAV
barrier also qualifies. The end of each command piece groups transitions
around copies of independent images. Until the last recording or submission
reference is released, changes to overlapping VA registrations invalidate
the pending bytes even if the alias disappears before publication.
The scheduler's graphics and compute queues publish in submission
order before nonshared guest fence events and deferred labels. This path
requires the XS wait scheduler and a matching GameOS NTDLL.
`XS_NO_READBACK=1` disables the experiment. `XS_LINEAR_TRACE=1` logs each
attempt, including rejected mappings.

Use the matching private header to build the fixture with the queue fixture's
compiler flags. Run it on the software runner with two host queues.
The 67-image case crosses the VA journal, multiple readback blocks and
transfer batches. It checks row padding, images already in copy-source
state and a temporary alias that must suppress exactly one publication.
It alternates small and large footprints with different contents after
completion, including 2 MiB and 4 MiB copies. Fully released 2 MiB blocks
can be partitioned for another size. The pool retains at most 64 MiB of
completely idle mappings. A partial block stays in its original size class
while any recording or submission holds a slot.

```sh
x86_64-w64-mingw32-gcc -O2 -Wall -I dlls/d3d12_xs -I "$wine_build/include" \
    -I include -I libs/vkd3d/include -I libs/vkd3d/include/vulkan \
    -o "$scene/xs-linear-readback.exe" tools/xs-replay/xs-linear-readback.c
for mode in 1 paired; do
    for ms in 0 2; do
        env -u DISPLAY WINE_GAMEOS=1 WINEPREFIX="$test_prefix" XS_COALESCE_MS="$ms" \
            XS_LINEAR_READBACK=1 XS_ASYNC_COMPUTE_Q="$mode" "$wine_build/wine" "$scene/xs-linear-readback.exe"
    done
done
```

With the bundled backend, `XS_ASYNC_COMPUTE_Q=paired` places two logical
DIRECT queues on the primary Vulkan queue. This preserves the compute
queue's waits, signal stream and completion fence while avoiding switches
between graphics queues on one physical engine. The fixture checks that the
two host queues have distinct fences and acquire the same Vulkan queue.
Mode `1` requests a second Vulkan queue where available. Mode `0` shares a
single logical DIRECT queue and does not exercise this two-queue test.

The fixture checks row padding, mapping reuse, interior aliases, registration
changes, and a dependent compute signal while CPU publication is delayed.
The experiment infers writes from transitions. It can copy unchanged data
and miss stores without a barrier. It skips transfers over 4 MiB, tiled and
physical mappings, and stale allocation epochs. It does not merge racing CPU
stores or order independent dedicated queues. Keep it off by default.

`XS_IRRADIANCE_EXACT=1` adds a subgroup vote at the verified forward VCC
branches of the captured `CS_Shade` and `CS_ShadeSecondary` shaders on 32-lane
hosts. The vote uses both halves of Wine's folded wave. Match the packet banks,
job buffers, previous atlas, and dispatch arguments when comparing output.

For water-light comparisons, `XS_WATER_WAVE_EXACT=1` runs the two known tiled-light
shaders with their original wave64 reduction order and non-IEEE FP32 addition.
Compare open water, shoreline and boat wakes with the switch unset and with it
set. Capture the volume output and GPU time of both passes.

### Screen-space indirect light

`XS_AMBIENT=screen` enables an experimental diffuse bounce on direct lists
in single-queue mode with the guest acceleration structure builder disabled.
Leave it unset to keep the original probe output. Numeric `XS_AMBIENT` values
still select the old constant diagnostic clear. No guest shader cache
invalidation is required.

The KBM launcher defaults to `XS_AMBIENT=screen`. Set `XS_AMBIENT=0` to
disable it there. On devices with typed RGBA16F UAV loads and stores, it
also adjusts the resolved scene colour before bloom and metering. The
temporal resolve must expose separate history and scene UAVs in table 1
at slots 17 and 20. Only the latter receives the adjustment. A 64 × 36 grid
of geometric mean luminance provides a local highlight threshold. A smooth
depth and probe concentration test fades the correction out for deep views
or broad illumination. The shader preserves alpha. It does not change
particle counts. Close outdoor views can resemble interiors, and rapid
camera changes can briefly expose the limits of the game's adaptation.

The cache pass produces a coarse, weighted estimate of visible radiance.
Before modifying the RGB9E5 output of a compatible temporal resolve, a
reduction measures how much of the view reaches into the distance and how
widely the diffuse light is distributed. The resolve lifts deficient values.
In enclosed views with highly concentrated illumination it also reduces
extreme outliers, preserving channel ratios up to packing error. A stale or
wrong-size field or invalid surface depth leaves the destination unchanged.

This is a screen-space approximation. It cannot see off-camera emitters,
reconstruct ray visibility, repair missing geometry or restore sun shadows.
It can attenuate an actual bright patch in a close view, miss a leak near a
window or briefly use the previous view's light after a cut. Compare depth,
incoming light, pre-bloom HDR and the final frame as the camera moves between
the interior and outdoors. Check actual lamps, openings and sunlit surfaces.

From `tools/xs-replay`, build the host-side fixture with the same kernels
that ship in the XS DLL.

```sh
x86_64-w64-mingw32-gcc -O2 -Wall -DWIDL_C_INLINE_WRAPPERS \
    screen-light-parity.c ../../dlls/d3d12_xs/screen_light.c \
    -o "$scratch/screen-light-parity.exe" -ld3d12 -luuid
```

Run the executable with no arguments to test cold and expired history,
invalid depth, and the same colored highlight in enclosed, deep and broadly
illuminated views.
For a captured input use `width height radiance.raw
depth.raw diffuse.raw`. Supply tightly packed rows in half-resolution
R11G11B10_FLOAT, full-resolution R16_FLOAT and full-resolution R32_UINT
respectively. The source bindings are cache table 1 slot 2 and probe resolve
table 1 slots 16 and 22. Check each capture's descriptor log. Use consecutive
frames to test motion. Feeding the same frame's cache back tests a stationary
approximation. The fixture checks the compute passes and their resource
barriers. A live run must also verify the producer bindings, guest state
restoration and subsequent passes.

### Replay captured frames

For captures made with the legacy 2,053-entry host sampler layout and the
19-state XS shader compiler, apply `renderdoc-replay-inline-samplers.diff`.
It expands the selected layout and set to 2,067 entries and restores slots
2048 through 2066 during replay. Add `legacy_inline_sampler_sets` to the capture
entry in `scene.json`, with one object per RDC in frame order. Each object has
the numeric Vulkan resource IDs `layout` and `set`. Use `null` for a frame
without this repair. A direct replay can set
`RDOC_XS_REPLAY_INLINE_SAMPLERS=<layout-id>:<set-id>`.

Build the headless replay helper against the same RenderDoc build. The RenderDoc
source tree provides the replay headers.

```sh
for tool in renderdoc-capture renderdoc-replay; do
    g++ -DRENDERDOC_PLATFORM_LINUX -std=c++17 -Wall -Wextra -Werror \
        -isystem "$renderdoc_source/renderdoc/api/replay" \
        "tools/xs-replay/$tool.cpp" -L "$renderdoc_build/lib" \
        -Wl,-rpath,"$renderdoc_build/lib" \
        -Wl,--export-dynamic-symbol=renderdoc__replay__marker \
        -lrenderdoc -ldl -o "$scene/$tool"
done
```

Use `--events` to map command offsets from the uncompressed frame stream to
RenderDoc events. The rows follow replay event order. Command buffers can be
recorded in a different order from their submission, and one recorded command
can appear in more than one replay event when a command buffer is reused.

```sh
"$scene/renderdoc-replay" "$capture" --events "$first_offset" "$second_offset"
```

The TSV includes the containing action event for API events such as barriers.
The command fails if any requested offset has no replay event.

Use `--work-profile` to check whether a replay optimization changes the
workload. It works on captures without a present. Run it in the same capped
replay environment as the image comparison.

```sh
"$scene/renderdoc-replay" "$capture" --work-profile 5 > "$scene/work.tsv"
```

Each zero-based pass runs two replays. The first collects invocation counts
for vertex, mesh, pixel and compute shaders (`vs`, `ms`, `ps`, `cs`), rasterized
primitives and samples passing the tests. The second collects only event
timestamps (`separate_time_ns`). Pipeline statistics and precise occlusion
queries can substantially increase the duration of short draws. The rows
cover leaf draws, mesh dispatches and compute dispatches. A dash means the
counter was unavailable. Mesh draws require mesh statistics support because
RenderDoc uses the mesh query pool for fragment counts on those draws.

Join by event ID within the same capture. The offset is the last API event
in the action, or zero if absent. Multiple actions can share an offset.
Retain the first pass to check warm-up and compare subsequent passes for
stable counts and coverage. Indirect work can change between replays,
including between the count and timing runs. Exclude unstable events from
matched comparisons. Event durations can overlap and include instrumentation
cost. Measure frame time separately during live play.

Start the application under `renderdoccmd capture`. For a Wine launch wrapper,
enable child hooks and expose the layer manifest via
`VK_ADD_IMPLICIT_LAYER_PATH`. Set `XS_HOLD_MAX_MS=180000` in the Wine launch
environment for captures with large initial states. RenderDoc can take several
seconds between submissions while it saves those states. Wine's normal queue
wait timeout can then release compute work before the graphics pass it needs.
Check the Wine log for `HELD_TOO_LONG` and nonzero `present` or `age` values
in `rel_value/flight/present/age` during the recorded frames before using them
as a rendering baseline.

Run `renderdoc-capture` to list the local capture
targets and their process IDs. Run it again with the target ID for the title
process at the desired shot. It requests two frames and prints the finalized
paths and original frame numbers.

In the scene manifest, list the captured filenames in `rdc` in frame order and
set `presents` to the number of capture files. Use `--baseline` with the entry
name to select a capture. Set `"implementation": "wine"` on additional Wine
entries to enable shader replacement. Add the matching screenshots to `live`
when available to check for exact RGB equality. Add corresponding RenderDoc
thumbnails to `live_thumbnails`. The runner downsamples each replay
to its thumbnail dimensions and checks the mean absolute RGB difference on an
8-bit scale. It allows five levels by default for thumbnail resizing and
compression. Set `thumbnail_mean_rgb_limit` to override that tolerance.
Run three independent offline replays of each frame.

```sh
python3 tools/xs-replay/xs-replay.py "$scene" --baseline wine \
    --replayer "$scene/renderdoc-replay" --repeat 3 \
    --output "$scene/replay-rdc"
```

The report records original frame numbers, image checksums, and pixel
comparisons. The runner requires consecutive frame numbers for a pair and
matching pixels across repeats. The helper saves the baseline presentation
produced when RenderDoc opens and replays the capture. The runner writes opaque RGB PNGs,
matching the display of the title swapchain. Use
`--spirv-replacement original.spv replacement.spv` to
validate and apply a Wine shader change to the same captures. The helper matches
the recorded shader by its original bytes. With the shader patch it opens the
same capture again with the replacement, preserving the full-frame replay path.
With a stock library it uses RenderDoc's shader replacement API on the open
capture. Additional baseline runs open the capture independently.
The report includes the mean and maximum absolute RGB differences and the
number of changed pixels for each repeat and replacement. Independent
baseline replays still require exact RGB matches.

Use the helper's texture inventory to locate the writes to the G-buffer, depth
and HDR textures. Export a texture at its producer event as raw bytes, PNG or EXR.
The inventory indices identify textures within each capture. Use
`--loaded-texture` to export attachments from the completed full-frame replay
directly after opening the capture. With the load-time shader patch, add
`--replace original.spv replacement.spv` to either texture mode to export
attachments from the same capture after substituting one captured shader.

```sh
"$scene/renderdoc-replay" "$scene/wine_frame193.rdc" --inventory
"$scene/renderdoc-replay" "$scene/wine_frame193.rdc" --texture 11 4 "$scene/depth.raw"
"$scene/renderdoc-replay" "$scene/wine_frame193.rdc" --shader 11 fragment "$scene/original.spv"
"$scene/renderdoc-replay" "$scene/wine_frame193.rdc" --texture \
    --replace "$scene/original.spv" "$scene/replacement.spv" 11 4 "$scene/edited-draw-depth.raw"
"$scene/renderdoc-replay" "$scene/wine_frame193.rdc" --loaded-texture \
    --replace "$scene/original.spv" "$scene/replacement.spv" 4 "$scene/edited-depth.raw"
```
