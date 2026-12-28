# Scarlett inline ray queries

The experimental path requires a matched XS and wined3d build with Vulkan
buffer device addresses, acceleration structures, inline ray queries and
triangle position fetch. The backend checks that the AS device address
matches its buffer address. It does not expose a general Windows DXR tier.

## Live checks

From the local workspace use `mod/play-kbm.sh`. The launcher selects hardware
mode for a single RTX 4090 in normal play. Set `XS_HW_RT=1` to request it
explicitly or `XS_HW_RT=0` for the previous path. Leave frame capture
enabled. Hardware mode turns off the ambient stand-in, translates the
XboxBvhBuilder batch and rehydrate imports, builds native BLAS and TLAS
storage and runs material resolve and sky miss passes. Initial driver
compilation can take many minutes. `XS_RT_COMPILE_WORKERS` controls concurrent
heavy compiles (1 to 12, default 4 in Wine and 12 in the RT launcher).
More workers increase memory pressure.

For diagnosis, set `XS_RT_STATS=1 XS_EI_PROBE=1` as well. Statistics use the
diagnostic UAV and are incompatible with XS_DIAG_TAGS and XS_NULL_PAGE_PROBE.
The extra atomics and indirect argument readbacks affect timings. Capture
frames with F7 in the actual game. From this directory run

```sh
python3 inline-ray-report.py "$title_log" "$capture_directory/corpus"
```

RT_INST measures input mapping. RT_GPU samples cumulative 32-bit counters
every 30 presents. The report accounts for one wrap per sample. Query counts
include continuations after rejected surfaces. The invalid counter tracks
otherwise eligible queries rejected for nonfinite origin or direction, or
an invalid restart distance. Hits count hardware triangle
intersections before the guest tests them. Leaf counts track guest traversal
of those triangles. EIPK checks the X component of indirect dispatch records
at command-list boundaries. It cannot establish pixel correctness or the
other two dimensions. Check the actual frames as well.

The bridge refits compatible in-place BLAS updates. It retains prebuild
sizes with the geometry layout across refits and clones. Independent refits
within one builder call can share a Vulkan build command. Repeated
destinations, scratch reuse and dependent operations end the group.
The host allocator retains GPU scratch slices until retirement. Large
builds and pool exhaustion use allocator-backed upload reservations.
Other updates and rehydrations rebuild from geometry. Compact
copies currently use full clones and report the full guest footprint.
Acceleration storage is retained until device destruction. The shader path
handles compute BVH32 and BVH64 triangle traversal. It does not cover
procedural intersection shaders, serialization or DispatchRays. Continuing at
the next representable distance cannot distinguish coplanar hits at equal T.

## Standalone fixture

Use a disposable test prefix. This test exercises raw SPIR-V and the
command-list entry points independently of the XboxBvhBuilder imports and
GFX10 translator.

From a scratch directory with absolute Wine source and build paths in
`src` and `build`, run

```sh
glslangValidator -V --target-env vulkan1.1 --target-env spirv1.4 \
    "$src/tools/xs-replay/inline-ray.comp" -o rt.spv
spirv-val --target-env vulkan1.1spv1.4 rt.spv
xxd -i rt.spv > rt.h
x86_64-w64-mingw32-gcc -mcrtdll=ucrt -O2 -D_UCRT -D__WINESRC__ -D__WINE_PE_BUILD \
    -I. -I"$src/dlls/d3d12_xs" -I"$build/include" -I"$src/include" \
    -I"$src/include/msvcrt" -I"$src/libs/vkd3d/include" -I"$src/libs/vkd3d/include/vulkan" \
    "$src/tools/xs-replay/inline-ray.c" -ld3d12 -lucrt -luuid -o rtxs28.exe
export WINE_GAMEOS=1 XS_VRAM_BUDGET_MB=2048 XS_COALESCE_MS=0 XS_SPARSE_BUFFERS=0
export VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation VK_LAYER_VALIDATE_SYNC=1
XS_HW_RT=0 "$build/wine" ./rtxs28.exe
XS_HW_RT=1 "$build/wine" ./rtxs28.exe
```

The disabled test checks the legacy XS estimate and zero host sizes. With RT
enabled, the fixture calls the XS device and command list tables for sizing,
building, cloning and updating. The private recording checks reject a
misaligned destination, a self-copy, a missing source and view sizes
outside the range from the build requirement to the backing allocation.
The same list rebuilds and clones indexed triangle geometry and refits
both the original and clone together from z=2 to z=0. It builds a top
level with the cloned geometry, changes the instance count from one
to 32 and back within one reserved view, updates its transform from
z=8 to z=3 and clones the result. A raw compute pipeline on the
same host list consumes the cloned top level by device
address. The XS queue and fence publish the result. Expect

```
00000025 deadbeef deadbeef deadbeef 40400000 3e800000 3f800000 3f800000 40400000 PASS
```

The words are instance ID 37, spatial miss, masked miss, distance miss, hit
distance 3, barycentric x 0.25, two object-space vertex components of 1
and object-to-world Z translation 3. Exit 2 with zero sizes means the requested
build is unavailable. Use a single ICD per run to distinguish hardware from
a software control.

Only use committed AS storage with native addresses and ordinary resident
buffer inputs. The caller must keep these resources alive through completion
and supply native BLAS addresses in the instance buffer. The fixture covers
triangle builds, same-range updates and full clones. Compaction, postbuild
queries, serialization, GPU-side guest instance conversion, procedural
geometry and DispatchRays remain outside this path.
