# Scarlett inline ray query fixture

Use a matched build of d3d12_xs and wined3d in a disposable test prefix. Set
`XS_HW_RT=1` for the fixture only. This enables Vulkan acceleration structure
builds and raw SPIR-V ray queries. The host still reports no general DXR tier.
The title imports a separate XboxBvhBuilder DLL. There is no interception of
those batched calls or lifting of GFX10 traversal loops in this test.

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
building, cloning and updating. It clones indexed triangle geometry, builds a
top level with that clone, then updates its transform from z=8 to z=3. A raw
compute pipeline on the same host list consumes the top level by device
address. The XS queue and fence publish the result. Expect

```
00000025 deadbeef deadbeef deadbeef 40400000 3e800000 PASS
```

The words are instance ID 37, spatial miss, masked miss, distance miss, hit
distance 3 and barycentric x 0.25. Exit 2 with zero sizes means the requested
build is unavailable. Use a single ICD per run to distinguish hardware from
a software control.

Only use committed AS storage with native addresses and ordinary resident
buffer inputs. The caller must keep these resources alive through completion
and supply native BLAS addresses in the instance buffer. The fixture covers
triangle builds, same-range updates and full clones. Compaction, postbuild
queries, serialization, GPU-side guest instance conversion, procedural
geometry and DispatchRays remain outside this path.
