# VIctory v2.1 backport validation

The Wine baseline is `4d766c58dae`, based on `ae3c2e67ce6`. It includes the
in-progress upload and detile changes, device-local resource allocation and
descriptor metadata, and speculative pipeline compilation. The candidate
includes the same work in `cf3f24ac3ee`.

## Shader checks

- The four instruction changes are in `7050497ad7c`, `de4df255b4f`,
  `a5dae5922ee`, and `3ac5a36b11d`. The built-in and native DLL builds passed.
  The Vulkan readback fixtures passed all 65,536 half patterns for each
  normalized conversion in both encodings and all 16 signed nibble inputs.
  The floating-point fixtures exercised packed destinations, extended source
  modifiers, inactive lanes, negative zero, turn boundaries and nonfinite
  values. The general FP32 readback fixture excludes FP32 subnormal inputs.
- Both sides of the comparison translated all 5,788 containers. The candidate
  produced zero new unhandled-instruction regressions and zero root-signature
  mismatches. All 2,895 changed SPIR-V modules passed Vulkan 1.3 validation.
- Water tiled lighting `5dc3b25986622949` maps to Wine container SHA-256
  `4efd015df76cccb2122197133b7dc5041e9e19bf4031aa38881bc4837ea0bf8b`.
  The local-light variant `6f225b641c5b0708` maps to
  `0a9271428c6a5a622eccf335223f1b5c207ece81fa231a4f3faff03adfb64c03`.
  Both exact SPIR-V modules validated. The native classifier selected the
  matching tiled blob on the RTX 4090 and rejected a byte-modified blob.
  The boat capture and water output comparison are outstanding.
- The exact irradiance modules validated with eight subgroup votes in Shade
  and seven in ShadeSecondary. Replacing the primary Shade module in the same
  frame 1582 capture changed the final image by 0.00163 mean 8-bit RGB levels.
  Two runs with the switch off differed by 0.00231 levels. The primary Shade
  dispatches are at capture offsets 33,127,360 and 33,234,880. The at-use
  binding audit was stopped after its resident memory reached 43 GB.
  Both kernels still need an at-use dispatch output comparison.
- The two packet banks in captures 1802 and 1803 each started with 3,529
  populated slots and the same 6,291,456 bytes. Both captures preserved all
  packet bytes from the first GatherVBuffer through GatherCopy to Shade.
  GatherCopy reproduced all 806 and 804 source tiles respectively. The saved
  reference captures contain a host upload to the aliased packet bank.
  The title-side writer or refresh condition for that upload is unconfirmed.

## Resource and pipeline checks

- The native root-state fixture exercised partial constants and forced
  restoration after a compute root write clobbered the same graphics root
  signature. The sweep fixture retained the original texture when a descriptor
  was rewritten after publication, then retired both textures after two
  unreachable scans. It also released the device with a new raw copy and
  sweep work outstanding.
- The windowless [raw sweep parity fixture](raw-sweep-parity.c) filled the
  1,471-page descriptor ring and evicted its oldest page after a completed
  submission. With async on and off, it kept the reachable texture, matched
  all 16 KiB of its GPU readback before and after eviction, and retired the
  unreachable copy at the current submission epoch. With `XS_TEST_UAV=1`,
  it verified that the async sweep retains a cached UAV with readable guest
  backing and retires it once that backing becomes inaccessible.
- On the RTX 4090, the async parity fixture logged 0.63–0.85 ms for the
  worker scan and 0.001–0.011 ms for present-side application. Total
  descriptor-lock wait was at most 0.001 ms in these runs.
  `RAW_SWEEP` reports the lock wait for scanning and applying separately.
  Full title stress and paired frame-time runs are outstanding.
- The [detile parity fixture](detile-parity.c) matched every payload byte for
  the sampled RGBA8, BC3, RGBA16 and RGBA32 textures. The same fixture verified
  CPU output for an XOR layout, for a queue marked to retry on the CPU, and
  with GPU detiling disabled. These runs cover single-mip 2D textures.
- The live corpus recorded 680 unique compute pipeline requests with all
  root-signature blobs present. Starting with an empty application cache,
  the offline warmer built ScreenProbes GenerateRayBins and GenerateShadowMasks
  Checkerboard NoHair in 50 ms and 2,741 ms. A fresh process opened the generated
  application cache read-only and loaded the shadow pipeline in 18 ms with
  the NVIDIA disk shader cache disabled. The larger probe and two cascade
  shadow pipelines were warmed in a separate application cache.

  | Compute pipeline | Empty application cache | Fresh process with prepared cache |
  | --- | ---: | ---: |
  | ScreenProbes ActivateRays | 275,323 ms | 265 ms |
  | ShadowRenderTiledCascadesPPPC | 12,742 ms | 67 ms |
  | ShadowRenderTiledCascadesAlphaPPPC | 16,325 ms | 72 ms |

  The fresh-process runs opened the application cache read-only with the
  NVIDIA disk shader cache disabled. Title startup comparisons and complete
  pipeline-cache regeneration remain outstanding.

## Performance and rollout

The first live comparison was stopped after it opened a foreground game window
and before it completed a performance pair. It is excluded from rollout
decisions. Boat and indoor frame-time comparisons are outstanding. Sweep,
graphics root deduplication, GPU detiling, and both lighting modes are opt-in.
