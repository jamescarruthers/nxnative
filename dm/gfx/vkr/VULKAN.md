# The Vulkan replay (Android)

`dm/gfx/vkr` replays the NVN record stream on Vulkan, as `dm/gfx/nvn/nvn_mtl.m` does on Metal: the record layer ([`hle_nvn.c`](../nvn/hle_nvn.c)) is the same, and this directory implements the replay interface it calls (the `mtl_*` functions of [`nvn_mtl.h`](../nvn/nvn_mtl.h) and [`nvn_obj.h`](../nvn/nvn_obj.h)). It is the first slice of the Android port's graphics: it runs and is tested on Linux against Mesa's software driver (lavapipe), on x86_64 and on arm64 under qemu-user, and the Linux and Android hosts link it (`dm/host/Makefile.linux`, `GFX=vk`, the default); no phone has run it yet.

The tables at the end are written by [`vkr_coverage.py`](vkr_coverage.py) from the code (`--check` fails when they are stale, when an opcode or an interface function has no entry, or when a feature key is not one the phone probe [`vk_features.c`](../../android/probes/vk_features.c) prints).

## Layout

Its own directory, not `dm/gfx/nvn`: the Mac and iOS builds compile every `dm/gfx/nvn/*.c` (`dm/host/Makefile` `GFX`, the gfx tests' `GFX`, `dm/ios/tools/gen_build.py` from the same list), and none of them globs `dm/gfx/vkr`. [`vkr.h`](vkr.h) stops an Apple compile with an error.

| File | What |
|---|---|
| [`vkr.h`](vkr.h) | the internal interface; the Vulkan entry points (loaded with `dlopen`: Android's loader exports only Vulkan 1.1) |
| [`vkr_device.c`](vkr_device.c) | instance, device, queue (headless); the required-features table `vkr_features` |
| [`vkr_pool.c`](vkr_pool.c) | memory pools behind one interface (`vkr_backing`) with two backings, `DM_VK_POOL`; the `mtl_addr` family |
| [`vkr_format.c`](vkr_format.c) | the format table: every NVN format, its Vulkan texture and vertex formats, or `[RED]` with the reason |
| [`vkr_bc.c`](vkr_bc.c) | BC1-BC5 and BC7 decoded on the CPU at upload, for a device without BC (`DM_VK_BC=cpu` forces it) |
| [`vkr_tex.c`](vkr_tex.c) | textures (made at first use, uploaded from guest storage through `dm/gfx/tex`'s deswizzle), views, texel buffer views of buffer textures, samplers, the texture and sampler pool registrations |
| [`vkr_shader.c`](vkr_shader.c), [`vkr_json.c`](vkr_json.c) | the shader library of the translation chain's [Vulkan output](../../../docs/reference/shaders.md#vulkan-output-of-the-translation-chain) by shader key, its reflection, programs and their pipeline layouts |
| [`vkr_pipe.c`](vkr_pipe.c) | graphics pipelines by key (dynamic rendering formats, vertex input, blend, topology class; the rest is dynamic state), compute pipelines, the pipeline cache on disk |
| [`vkr_exec.c`](vkr_exec.c) | the record walk (`mtl_exec`), per-queue state, render passes, clears, draws, multi-draws, dispatches, transfers, occlusion queries, the render condition; the opcode table `vkr_op_status` |
| [`vkr_submit.c`](vkr_submit.c) | submissions, the completion thread, fences, counters, the present (to the swapchain, else offscreen: `vkr_screen`, `DM_NVN_SHOT`, DM_CTL `shot`), the present progress |
| [`vkr_present.c`](vkr_present.c) | the front end's surface and its swapchain: acquire, the picture's placement (letterbox, shape, crop, flip) and its shape reported to the front end, present; the front-end entry points |
| [`vkr_front.h`](vkr_front.h) | what the Android front end calls (below) |
| [`vkr_shot.c`](vkr_shot.c) | PNG / PPM writer |
| [`vkr_stubs.c`](vkr_stubs.c) | the interface functions with nothing to do on Vulkan, or not written yet (each with its marker); the Metal backend's DM_CTL diagnostics and pipeline prebuild tool, which answer with a red line |

## In the host

`dm/host/Makefile.linux` compiles every `vkr_*.c` into `dmhost` with the host's flags in place of `linux/gfx_null_linux.c` (`GFX=vk`, the default for `TARGET=linux` and `TARGET=android`; `GFX=null` links the null replay). Besides the interface of `nvn_mtl.h` and `nvn_obj.h`, the host calls a few functions `nvn_mtl.m` defines on Apple platforms, declared in [`vkr.h`](vkr.h): `mtl_present_progress` (`hle_vi.c`'s frame history: a present's ticket is its submission's fence, handed on when the submission completed), `mtl_pso_prebuild_tool` (`DM_PSO_PREBUILD=tool` / `export` stops with a red line and exit status 1: there is no Vulkan prebuild), and the DM_CTL commands of `hle_hid.c`: `shot` (the picture of a later present, from the swapchain image when there is a surface, else the offscreen copy) and `texlist` work; `texraw`, `texdump`, `passdump`, `bufsnap`, `restop` and `memtrim` log a red line. The present also reports the picture's shape to the front end (`front_picture_shape`), which the Android front end maps touches with. On Android the app's front end ([its README](../../android/app/README.md)) calls [`vkr_front.h`](vkr_front.h).

## Build and test (Linux, no phone)

```
make -C dm/gfx/tests -f Makefile.linux GAME=<base game title ID> check
# arm64, under qemu-user on Ubuntu's arm64 lavapipe (the replay compiled with the host's flags):
dm/gfx/tests/linux/arm64_vk_sysroot.sh <folder>
make -C dm/gfx/tests -f Makefile.linux GAME=<base game title ID> ARCH=aarch64 CC="clang --target=aarch64-linux-gnu" VK_SYSROOT=<folder> check-qemu
```

builds `build/linux-<arch>/t_vk_nvn` (git-ignored) and runs it under each pool backing. The test ([`t_vk_nvn.c`](../tests/linux/t_vk_nvn.c)) calls the real NVN API of the record layer as a game would, with shaders from GLSL fixtures passed through the chain's own Vulkan output step ([`vk_fixtures.py`](../tests/linux/vk_fixtures.py)): a textured triangle into a window texture, read back and presented; indexed draws with a depth test on D24S8 and D32F whose near quad only survives NVN's depth mode, by depth clip control and by the specialization constant; the completion order (with the GPU held at a gate, the sync, the event and a copy's destination all stay unwritten until it opens); presentation through a swapchain on a headless surface (`VK_EXT_headless_surface` stands for the phone's window: letterbox, layer shape, crop, flip, a resize, the surface lost); a separate texture with a separate sampler and a storage buffer a pixel shader writes; indirect-count multi-draws, occlusion counters across reports and resets and the render condition from landed and in-flight reports; a compute dispatch writing a storage image and buffer, and an indirect one; a geometry shader; the alpha test; push constants; a buffer texture; tessellation; a geometry shader's viewport index; transform feedback (capture, its offsets, the primitives-written counter, pause and resume, `DrawTransformFeedback`); `DrawTexture`; BC1 and BC7 textures (sampled by the device in the import run, decoded on the CPU in the copy run, `DM_VK_BC=cpu`); logic op, polygon mode and line width, depth clamp, polygon offset and two-sided stencil; samples passed per NVN queue; pipeline statistics and primitives generated; a custom border color and the MIN / MAX reduction filters; the pipeline cache written, then read by the second run (`--cache-read`); and the host's other calls above (the present progress, DM_CTL `shot` offscreen and from a swapchain image only the shot reads back, the picture's shape reported to the front end, the prebuild tool's answer). `VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation` (Debian's `vulkan-validationlayers`) runs it under the validation layer. The build's x86_64 pieces: [`hle_x86.py`](../tests/linux/hle_x86.py) (hle.h's arm64 stubs as an overlay), [`nvn_thunks_x86.py`](../tests/linux/nvn_thunks_x86.py) (the slot trampolines of `nvn_thunks.S`), [`x86_compat.h`](../tests/linux/x86_compat.h), and the host shims in [`t_vk_host.c`](../tests/linux/t_vk_host.c). The host's own Linux compat layer (`dm/host/linux`) is compiled from its sources unchanged.

## Design

- **Completion.** One timeline semaphore counts submissions; a completion thread waits for each, then does its effects a guest can see (pool ranges copied back, event values, counters, the present's picture) and only then publishes the fence (`mtl_completed_fence`). A sync is ready only after all of that.
- **Memory pools.** GPU address = CPU address, as on Metal: every pool gets one `VkBuffer` over its range. `DM_VK_POOL=import` uses `VK_EXT_external_memory_host` (the guest's pages, zero-copy); `copy` gives the pool device memory, filled from guest memory when a submission is committed (after every earlier one completed) and the ranges the submission's commands wrote copied back at completion; `auto` (default) imports when the device can. The copy backing is the fallback, and slow for large pools (each commit copies whole pools): a third backing (AHardwareBuffer) may be what a phone needs.
- **Render passes.** Dynamic rendering, begun at the first draw or clear after the targets change, ended by any transfer, barrier or submission end; a whole-target clear becomes the pass's load operation. Barriers are conservative (all commands, all memory) at each pass end and transfer; after a dispatch, the barrier before the next command waits only for the compute stage's shader writes.
- **State.** Viewports and scissors (with their counts: viewports past the first with `multiViewport`, each with the one depth range and, past the first, the whole target as scissor, as the record keeps only the first of each), cull mode, front face, topology, depth and stencil tests and ops (both faces), depth bias, depth bounds, blend constants, primitive restart, rasterizer discard and line width are Vulkan 1.3 dynamic state; a pipeline is keyed by program, attachment formats, vertex input, blend and write masks, polygon mode, depth clamp, logic op, the alpha test's function, a patch's control points and the topology class. Viewport swizzles: `NEGATIVE_Y` alone mirrors the viewport, as on Metal; any other needs `VK_NV_viewport_swizzle`, which only NVIDIA's drivers have (not Adreno), and is drawn unswizzled with a red line. Point size, sample mask and conservative raster are not in the record (`hle_nvn.c` only logs them).
- **Shaders.** Sets as the chain emits them (vertex 0, pixel 1, ...), not repacked: a program whose sets pass `maxBoundDescriptorSets` is refused with a red line (the reflection's `patch` offsets would allow repacking). NVN's GL depth mode (near = -w): `negativeOneToOne` where the device has `VK_EXT_depth_clip_control`, else the shaders' `DMSH_VK_SPEC_DEPTH_GL` specialization constant (the test runs both). Uniform buffers bind as the reflection names them; `c[1]` from the reflection; push constants (`c[24]`, `DMSH_PUSH_BANK`) from the queue's pushed bytes, and storage buffers whose address was pushed (`sbuf_push`); the other driver banks (`drvcb`) read zeros (red). The alpha test: the pixel shader's `DMSH_VK_SPEC_ALPHA_FUNC` constant from the pipeline key, its reference pushed (`DMSH_VK_PUSH_ALPHA_REF`). Buffer textures are uniform (or storage) texel buffer views over the texture's storage; one not aligned to `minTexelBufferOffsetAlignment` is not bound (red), since the element offset bank (`tbias`) reads 0.
- **Origin.** A lower-left target keeps a positive viewport height and mirrored winding, and the present flips rows; an upper-left one gets a negative-height viewport.
- **Multi-draws.** `MultiDraw*IndirectCount` is `vkCmdDraw*IndirectCount` (`drawIndirectCount`). The record layer writes a small call (up to 1024 draws) as one draw record per possible draw; the walk joins the run back into one call (same count address, primitive and buffers, a constant stride). A larger call is one `OP_MULTI_DRAW` record.
- **Counters.** Each run of draws inside a pass, while samples-passed counting is on (from the first reset, or the first report for a game that never resets), is one Vulkan occlusion query (`PRECISE` when the device has `occlusionQueryPrecise`), ended at the pass end, a reset or a report. The completion thread adds the segments' results to the NVN queue's own count in record order, zeroes it at a reset and writes `{count, timestamp}` at a report, as nvn_mtl.m's visibility buffers do. `TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN` is counted the same way with a transform feedback stream query, and the pipeline statistics (`INPUT_VERTICES` to `CLIPPER_OUTPUT_PRIMITIVES`) and `PRIMITIVES_GENERATED` (the clipper's invocations) with one pipeline statistics query (`pipelineStatisticsQuery`; `TESS_CONTROL_SHADER_INVOCATIONS` counts patches). `TESS_EVALUATION_SHADER_PRIMITIVES` and `ZCULL_STATS` have no Vulkan query and report 0 (red). Each submission keeps a pool of 4096 queries of each kind, reset on the host (`hostQueryReset`) when it completes. A finalized queue's counters are freed after the submissions in flight.
- **Render condition.** `SetRenderEnable(Conditional)` is evaluated on the CPU at replay, as on Metal (`VK_EXT_conditional_rendering` tests one 32-bit word against zero; NVN compares two 64-bit counters): from memory once the reports that write the operands have completed; a report in flight is known by what it will write (a timestamp report's counter is 0, `ReportValue` its value), a samples-passed result is unknown and the draw is made. A false block drops draws and clears.
- **Compute.** The program bound with stage bit `0x20` is the queue's compute program, kept beside the graphics one. A dispatch runs outside any render pass with the stage's storage buffers, textures and storage images (an image bind's own view: one level, identity mapping, an sRGB format as its UNORM twin; the image in `GENERAL`); later commands see its writes through a barrier from the compute stage's shader writes to every later command.
- **Geometry shaders** are native (`geometryShader`); the GL depth constant goes to the last stage before the rasterizer.
- **Tessellation** is native (`tessellationShader`): `PATCHES` draws with the program's hull and domain modules, `SetPatchSize` as the pipeline's control points. The domain's tessellation modes (primitive, spacing, winding, point mode) come from the reflection's `tess_mode` of the domain shader, else the hull's (the control section), written into the domain module's execution modes; the domain origin is lower-left (GL). A domain shader without a hull shader is not drawn (red): `hle_nvn.c` does not record `SetInnerTessellationLevels` / `SetOuterTessellationLevels`, and Metal skips these draws too.
- **Transform feedback** is native (`VK_EXT_transform_feedback`, from the chain's `xfb` decorations). The game's control buffer words 0 to 3 are Vulkan's counter buffers: a capture begins from 0 (`BeginTransformFeedback`) or from the words (`Resume`, and a capture continued after a pass break), and ends writing them (`End`, `Pause`). A capture is active over the draws of one pipeline in one pass, so a pipeline change inside it ends the pass (a cost, on a tiler). `DrawTransformFeedback` is `vkCmdDrawIndirectByteCountEXT` over buffer 0's word with its stride. Without the extension nothing is captured (red).
- **`DrawTexture`** is a blit per target (the sampler's filter), with red lines for what a blit cannot do: scissor, channel mask, blending, depth.
- **BC textures** on a device without `textureCompressionBC` (most Android GPUs): BC1 to BC5 and BC7 are decoded on the CPU at upload into RGBA8 / R8 / RG8 (`vkr_bc.c`, checked against Pillow's decoder); BC6H is not drawn (red). ASTC is used as stored where the device has it (red otherwise); NVN has no ETC2 formats.
- **Samplers.** Reduction modes MIN / MAX with `samplerFilterMinmax`; a border color other than Vulkan's three with `VK_EXT_custom_border_color` (`customBorderColorWithoutFormat`, up to the device's count), else the nearest of the three (red).
- **Pipeline cache.** One `VkPipelineCache` for every pipeline, read at the first pipeline and written by `mtl_arch_save` (the host calls it at its checkpoints and at exit) when pipelines were added since the last write: `vk-<vendorID>-<deviceID>.cache`, written to a `.tmp` file and renamed. Its folder is the one Metal keeps its pipeline archive in: `DM_PSO_ARCHIVE` (`off` = no file), else `pso_archive` beside the folder of `DM_PSO_USER` or `DM_SAVE`. A file whose header names another vendor, device or `pipelineCacheUUID` (a driver update) is ignored, and so is one the driver refuses.

## Presentation (the front end's calls)

[`vkr_front.h`](vkr_front.h) is the Android front end's interface; its three signatures stay as they are:

| Call | What |
|---|---|
| `int vkr_front_surface_android(void *anative_window, int width, int height)` | Makes a `VkSurfaceKHR` from the `ANativeWindow *` (`VK_KHR_android_surface`; Android builds only, elsewhere it logs a red line and returns 0) and presents to it from the next frame; the size is the window's in pixels, used when the surface reports none. Returns 1 when the surface can be presented to. A surface set before replaces the one before it. Call it from `surfaceCreated` / `surfaceChanged` with a new window; the window must stay valid until `vkr_front_surface_lost` returns (`vkCreateAndroidSurfaceKHR` holds its own reference while the surface lives). |
| `void vkr_front_surface_lost(void)` | The window is going (`surfaceDestroyed`): waits for the GPU work that uses it, destroys the swapchain and the surface, and presents offscreen again until the next surface. Returns once nothing uses the window. |
| `void vkr_front_resize(int width, int height)` | The window's size changed: the swapchain is made again at the next present. |

All three can be called from any thread (the front end's UI thread); they take the presentation lock, which a present holds from its acquire to its `vkQueuePresentKHR`. The swapchain: FIFO, at least three images (`minImageCount + 1`), the format matching the window texture's sRGB-ness so its bytes pass through unconverted, `currentExtent` (the requested size when the surface leaves it to the swapchain), identity transform when offered (pre-rotation is not handled: the compositor rotates). The picture is placed as on Metal: the layer shape (`mtl_present_layer`, `mtl_present_screen`), letterboxed with black bars unless within 1% of the window's aspect, the crop rectangle applied, rows flipped for a lower-left origin, copied with `vkCmdBlitImage` (nearest when the size is unchanged). An image is acquired with a one-second timeout; out-of-date and suboptimal results make the swapchain again, a lost surface goes back offscreen. Pacing: a frame period longer than 1.5 refreshes waits before the acquire; nothing else paces (FIFO blocks at the display's rate).

## Next steps, in order

1. A first phone run of `t_vk_nvn` (arm64 build: `Makefile.linux` `all-bin` with the NDK) with the probe output compared (`vkr_coverage.py --probe`), then the front end's surface on a real `ANativeWindow`: rotation (pre-transform), pacing from `mtl_fps_target`, present timing.
2. The pool backing decided on the phone (import, copy, or a new AHardwareBuffer backing), with the import's interaction with the host's write-protected pool pages (`nvn_dirty.c`) checked there.
3. The shader library as games ship it: the stamp check and the packed `.img` read; the driver banks (`drvcb` other than push constants) and support-buffer contents as nvn_mtl.m fills them; the buffer textures' element offsets (`tbias`) for one not aligned to the device's texel buffer alignment; texture and image pools as descriptor arrays.
4. On the phone: whether its driver exposes `VK_EXT_transform_feedback` (Adreno's may not: then captures are not made, red), `depthBounds` and `pipelineStatisticsQuery`; the BC decode's cost at upload; the pass breaks a capture makes.
5. Texture coverage: texture views with another format (`MUTABLE_FORMAT` images, at the cost of the phone's framebuffer compression), packed depth-stencil uploads and readbacks, multisample resolve paths, layered rendering (rendering into a view of several layers or a 3D texture's slices), BC6H.
6. Barriers narrowed further: each pass end and transfer is still a full barrier.

## Coverage

<!-- vkr_coverage.py: generated from here -->

### Summary

- Record opcodes (66): 2 handled by the queue, 35 implemented, 5 not yet, 24 partial
- Interface functions (172): 61 implemented, 20 not yet, 60 nothing to do, 31 partial
- Device features asked for (38): 4 optional, 4 required, 30 wanted

### Record opcodes

| Opcode | Vulkan replay |
|---|---|
| `OP_END` | implemented |
| `OP_JUMP` | implemented |
| `OP_BEGIN` | implemented |
| `OP_CALL` | implemented |
| `OP_SIGNAL_EVENT` | implemented |
| `OP_REPORT_COUNTER` | partial |
| `OP_COPY_B2B` | implemented |
| `OP_UPDATE_UB` | implemented |
| `OP_SET_RT` | partial |
| `OP_CLEAR_COLOR` | partial |
| `OP_CLEAR_DS` | partial |
| `OP_VIEWPORTS` | partial |
| `OP_SCISSOR` | implemented |
| `OP_DEPTH_RANGE` | partial |
| `OP_BIND_PROGRAM` | partial |
| `OP_BIND_STATE` | partial |
| `OP_BIND_VATTR` | implemented |
| `OP_BIND_VSTREAM` | partial |
| `OP_BIND_VBUF` | implemented |
| `OP_BIND_UBO` | implemented |
| `OP_BIND_SSBO` | implemented |
| `OP_BIND_TEX` | partial |
| `OP_BIND_SAMP` | implemented |
| `OP_STENCIL` | implemented |
| `OP_POLY_OFFSET` | implemented |
| `OP_DRAW` | partial |
| `OP_DRAW_IDX` | partial |
| `OP_DISPATCH` | implemented |
| `OP_BARRIER` | implemented |
| `OP_SET_TEX_POOL` | implemented |
| `OP_SET_SAMP_POOL` | implemented |
| `OP_COPY_B2T` | partial |
| `OP_COPY_STRIDE` | implemented |
| `OP_BLEND_COLOR` | implemented |
| `OP_COPY_T2B` | partial |
| `OP_BIND_IMG` | partial |
| `OP_COPY_T2T` | partial |
| `OP_RESET_COUNTER` | partial |
| `OP_CLEAR_TEX` | partial |
| `OP_CLEAR_BUF` | implemented |
| `OP_DEPTH_CLAMP` | implemented |
| `OP_RENDER_COND` | implemented |
| `OP_FENCE_SYNC` | implemented |
| `OP_TF_BIND` | implemented |
| `OP_TF_STATE` | implemented |
| `OP_RAST_DISCARD` | implemented |
| `OP_VP_SWIZZLE` | partial |
| `OP_BIND_TEX1` | partial |
| `OP_PRIM_RESTART` | partial |
| `OP_BIND_UBO_SMALL` | implemented |
| `OP_BIND_VBUF1` | implemented |
| `OP_DRAW_TEX` | partial |
| `OP_ALPHA_REF` | implemented |
| `OP_PUSH_CONST` | implemented |
| `OP_DLSS` | not yet |
| `OP_MULTI_DRAW` | implemented |
| `OP_WAIT_EVENT` | handled by the queue |
| `OP_WAIT_SYNC` | handled by the queue |
| `OP_PATCH_SIZE` | implemented |
| `OP_LINE_WIDTH` | partial |
| `OP_AS_BUILD` | not yet |
| `OP_AS_COPY` | not yet |
| `OP_BIND_AS` | not yet |
| `OP_RT_DISPATCH` | not yet |
| `OP_DEPTH_BOUNDS` | partial |
| `OP_REPORT_VALUE` | implemented |

### Interface functions

| Function | Vulkan replay | File | Note |
|---|---|---|---|
| `mtl_init` | implemented | vkr_device.c |  |
| `mtl_vbuf_stats` | nothing to do | vkr_stubs.c | a Metal replay statistic: reads zero |
| `mtl_set_depth_zero` | implemented | vkr_exec.c |  |
| `mtl_device_reset_depth` | implemented | vkr_exec.c |  |
| `mtl_set_origin_lower_left` | implemented | vkr_exec.c |  |
| `mtl_set_queue_origin_lower_left` | implemented | vkr_exec.c |  |
| `mtl_pool_add` | implemented | vkr_pool.c |  |
| `mtl_pool_add_flags` | implemented | vkr_pool.c |  |
| `mtl_pool_addressed` | nothing to do | vkr_pool.c | every pool is addressable through its buffer |
| `mtl_pool_unaddress` | nothing to do | vkr_pool.c | as mtl_pool_addressed |
| `mtl_pool_del` | implemented | vkr_pool.c |  |
| `mtl_pool_replace` | partial | vkr_pool.c | not atomic for lookups on the replay thread: a sparse pool's runs are swapped one at a time |
| `mtl_vbuf_add` | not yet | vkr_pool.c |  |
| `mtl_vbuf_del` | not yet | vkr_pool.c |  |
| `mtl_vbuf_drop_pool` | not yet | vkr_pool.c |  |
| `mtl_vbuf_drop_range` | not yet | vkr_pool.c |  |
| `mtl_vtex_drop_pool` | not yet | vkr_pool.c |  |
| `mtl_vtouch_add` | not yet | vkr_pool.c |  |
| `mtl_sparse_alias_delta` | not yet | vkr_pool.c |  |
| `mtl_alias_drop_pool` | nothing to do | vkr_pool.c | no storage-sharing table: textures own their images |
| `mtl_sp_phys_gone` | nothing to do | vkr_pool.c | no sparse placement tiles: nothing shares a physical pool's memory |
| `mtl_addr` | implemented | vkr_pool.c |  |
| `mtl_addr_known` | implemented | vkr_pool.c |  |
| `mtl_pool_span` | implemented | vkr_pool.c |  |
| `mtl_ub_snap_mode` | nothing to do | vkr_stubs.c | uniform updates are recorded in order (OP_UPDATE_UB → vkCmdUpdateBuffer); no submit-time snapshots |
| `mtl_ubq_begin` | nothing to do | vkr_stubs.c | no submit-time snapshots on Vulkan (mtl_ub_snap_mode) |
| `mtl_ubq_take` | nothing to do | vkr_stubs.c | no submit-time snapshots on Vulkan (mtl_ub_snap_mode) |
| `mtl_ubq_seal` | nothing to do | vkr_stubs.c | no submit-time snapshots on Vulkan (mtl_ub_snap_mode) |
| `mtl_ubq_set` | nothing to do | vkr_stubs.c | no submit-time snapshots on Vulkan (mtl_ub_snap_mode) |
| `mtl_ubq_release` | nothing to do | vkr_stubs.c | no submit-time snapshots on Vulkan (mtl_ub_snap_mode) |
| `mtl_b2t_snap_on` | nothing to do | vkr_stubs.c | buffer-to-texture sources are read by the GPU in order; no submit-time snapshots |
| `mtl_b2tq_begin` | nothing to do | vkr_stubs.c | no submit-time snapshots on Vulkan (mtl_ub_snap_mode) |
| `mtl_b2tq_take` | nothing to do | vkr_stubs.c | no submit-time snapshots on Vulkan (mtl_ub_snap_mode) |
| `mtl_b2tq_seal` | nothing to do | vkr_stubs.c | no submit-time snapshots on Vulkan (mtl_ub_snap_mode) |
| `mtl_b2tq_set` | nothing to do | vkr_stubs.c | no submit-time snapshots on Vulkan (mtl_ub_snap_mode) |
| `mtl_b2tq_release` | nothing to do | vkr_stubs.c | no submit-time snapshots on Vulkan (mtl_ub_snap_mode) |
| `mtl_sb_snap_on` | nothing to do | vkr_stubs.c | compute storage buffers are bound in the pools themselves; no submit-time snapshots (a Metal replay optimization) |
| `mtl_cs_ro_mask` | nothing to do | vkr_stubs.c | no submit-time snapshots on Vulkan (mtl_ub_snap_mode) |
| `mtl_sbq_begin` | nothing to do | vkr_stubs.c | no submit-time snapshots on Vulkan (mtl_ub_snap_mode) |
| `mtl_sbq_take` | nothing to do | vkr_stubs.c | no submit-time snapshots on Vulkan (mtl_ub_snap_mode) |
| `mtl_sbq_seal` | nothing to do | vkr_stubs.c | no submit-time snapshots on Vulkan (mtl_ub_snap_mode) |
| `mtl_sbq_set` | nothing to do | vkr_stubs.c | no submit-time snapshots on Vulkan (mtl_ub_snap_mode) |
| `mtl_sbq_release` | nothing to do | vkr_stubs.c | no submit-time snapshots on Vulkan (mtl_ub_snap_mode) |
| `mtl_res_counts` | partial | vkr_stubs.c | the line has no Vulkan counts yet |
| `mtl_res_snapshot` | partial | vkr_stubs.c | reads zero: the Vulkan objects are not counted yet |
| `mtl_prepare` | nothing to do | vkr_exec.c | no pipeline prewarm on Vulkan yet |
| `mtl_sub_begin` | implemented | vkr_submit.c |  |
| `mtl_sub_ready` | partial | vkr_submit.c | counter timestamps are taken at completion, not at the submission's GPU start |
| `mtl_queue_activate` | implemented | vkr_exec.c |  |
| `mtl_queue_forget` | implemented | vkr_exec.c |  |
| `mtl_dlss_forget` | nothing to do | vkr_stubs.c | DLSS is not replayed on Vulkan (OP_DLSS) |
| `mtl_sub_copy` | implemented | vkr_exec.c |  |
| `mtl_sub_event` | implemented | vkr_submit.c |  |
| `mtl_sub_counter` | implemented | vkr_submit.c |  |
| `mtl_sub_report_value` | implemented | vkr_submit.c |  |
| `mtl_sub_commit` | implemented | vkr_submit.c |  |
| `mtl_completed_fence` | implemented | vkr_submit.c |  |
| `mtl_last_fence` | implemented | vkr_submit.c |  |
| `mtl_pool_stats` | implemented | vkr_pool.c |  |
| `mtl_wait` | implemented | vkr_submit.c |  |
| `mtl_wait_acq` | implemented | vkr_submit.c |  |
| `mtl_finish` | implemented | vkr_submit.c |  |
| `mtl_drain` | implemented | vkr_submit.c |  |
| `mtl_set_present_suspended` | not yet | vkr_stubs.c |  |
| `mtl_drop_queued_presents` | nothing to do | vkr_stubs.c | presents are not queued: each completes with its submission |
| `mtl_suspend_drain` | implemented | vkr_submit.c |  |
| `mtl_arch_save` | implemented | vkr_pipe.c |  |
| `mtl_warm_stop` | nothing to do | vkr_stubs.c | no pipeline prewarm on Vulkan yet |
| `mtl_device` | not yet | vkr_stubs.c |  |
| `mtl_device_classic` | not yet | vkr_stubs.c |  |
| `mtl_nvn_event` | not yet | vkr_stubs.c |  |
| `mtl_wait_gl_event` | not yet | vkr_stubs.c |  |
| `mtl_depth_bounds_hw` | implemented | vkr_stubs.c |  |
| `mtl_ext_tex` | not yet | vkr_stubs.c |  |
| `mtl_ext_tex_release` | not yet | vkr_stubs.c |  |
| `mtl_present_ext` | not yet | vkr_stubs.c |  |
| `mtl_present_layer` | implemented | vkr_present.c |  |
| `mtl_present_screen` | implemented | vkr_present.c |  |
| `mtl_set_fstep_fine` | partial | vkr_stubs.c | no display yet: the answer of an offscreen replay |
| `mtl_set_vrr_fps` | partial | vkr_stubs.c | no display yet: the answer of an offscreen replay |
| `mtl_set_present_cap_fps` | partial | vkr_stubs.c | no display yet: the answer of an offscreen replay |
| `mtl_present_edr` | partial | vkr_stubs.c | SDR present: the headroom is not used |
| `mtl_hdr_requested` | implemented | vkr_stubs.c |  |
| `mtl_hdr_set_requested` | implemented | vkr_stubs.c |  |
| `mtl_hdr_game_native` | partial | vkr_stubs.c | the game's imports are not looked at: no HDR present to choose |
| `mtl_hdr_mode_shown` | implemented | vkr_stubs.c |  |
| `mtl_hdr_mode_allowed` | implemented | vkr_stubs.c |  |
| `mtl_hdr_mode_next` | implemented | vkr_stubs.c |  |
| `mtl_hdr_vi` | partial | vkr_stubs.c | SDR output: vi answers SDR |
| `mtl_hdr_vi_answer` | partial | vkr_stubs.c | SDR: no HDR output yet |
| `mtl_present_wait` | implemented | vkr_submit.c |  |
| `mtl_present_texture_ready` | implemented | vkr_submit.c |  |
| `mtl_present_wait_timeout` | implemented | vkr_submit.c |  |
| `mtl_present_wait_texture` | implemented | vkr_submit.c |  |
| `mtl_exec` | partial | vkr_exec.c | record by record: what each opcode does is the opcode table (vkr_op_status) |
| `mtl_sub_fill` | implemented | vkr_exec.c |  |
| `mtl_exec_rest` | nothing to do | vkr_exec.c | no pass lookahead across handles yet |
| `mtl_present` | partial | vkr_submit.c | a swapchain on the front end's surface, else offscreen (vkr_screen); no HDR; pacing past one refresh by waiting before the acquire |
| `mtl_present_flush` | implemented | vkr_submit.c |  |
| `mtl_present_test_stall` | nothing to do | vkr_stubs.c | no present thread: presents are copies in the submission order |
| `mtl_display_hz` | partial | vkr_stubs.c | no display yet: the answer of an offscreen replay |
| `mtl_set_tex_pool_n` | implemented | vkr_tex.c |  |
| `mtl_set_samp_pool_n` | implemented | vkr_tex.c |  |
| `mtl_set_frame` | implemented | vkr_submit.c |  |
| `mtl_ub_present` | partial | vkr_stubs.c | no display yet: the answer of an offscreen replay |
| `mtl_gpu_ms` | not yet | vkr_stubs.c |  |
| `mtl_ab_gpu` | nothing to do | vkr_stubs.c | a Metal replay statistic: reads zero |
| `mtl_gpu_span` | nothing to do | vkr_stubs.c | a Metal replay statistic: reads zero |
| `mtl_gpu_queue_ms` | nothing to do | vkr_stubs.c | a Metal replay statistic: reads zero |
| `mtl_gpu_done` | not yet | vkr_stubs.c |  |
| `mtl_stats` | nothing to do | vkr_stubs.c | a Metal replay statistic: reads zero |
| `mtl_args_stats` | nothing to do | vkr_stubs.c | a Metal replay statistic: reads zero |
| `mtl_use_stats` | nothing to do | vkr_stubs.c | a Metal replay statistic: reads zero |
| `mtl_drawable_ns_take` | partial | vkr_stubs.c | no display yet: the answer of an offscreen replay |
| `mtl_bw` | nothing to do | vkr_stubs.c | a Metal replay statistic: reads zero |
| `mtl_udc_saved_bytes` | nothing to do | vkr_stubs.c | a Metal replay statistic: reads zero |
| `mtl_has_window` | implemented | vkr_stubs.c |  |
| `mtl_fps_target` | partial | vkr_stubs.c | 60 (NVN's default interval); power modes, DM_FPS and the game's own 30 fps are not followed yet |
| `mtl_warm_wait` | nothing to do | vkr_stubs.c | no pipeline prewarm runs on Vulkan yet: nothing to wait for |
| `mtl_link_active` | not yet | vkr_stubs.c |  |
| `mtl_link_wait_tick` | partial | vkr_stubs.c | no display yet: the answer of an offscreen replay |
| `mtl_link_wait_ticks` | partial | vkr_stubs.c | no display yet: the answer of an offscreen replay |
| `mtl_link_ready_tick` | partial | vkr_stubs.c | no display yet: the answer of an offscreen replay |
| `mtl_link_ready_ticks` | partial | vkr_stubs.c | no display yet: the answer of an offscreen replay |
| `mtl_link_drain_take_ns` | partial | vkr_stubs.c | no display yet: the answer of an offscreen replay |
| `mtl_link_rate` | partial | vkr_stubs.c | no display yet: the answer of an offscreen replay |
| `mtl_link_mode_set` | partial | vkr_stubs.c | no display yet: the answer of an offscreen replay |
| `mtl_presented_time` | not yet | vkr_stubs.c |  |
| `mtl_frame_pacing_times` | partial | vkr_stubs.c | no display yet: the answer of an offscreen replay |
| `mtl_link_tick` | partial | vkr_stubs.c | no display yet: the answer of an offscreen replay |
| `mtl_present_queue_ms` | partial | vkr_stubs.c | no display yet: the answer of an offscreen replay |
| `mtl_link_stalled` | partial | vkr_stubs.c | no display yet: the answer of an offscreen replay |
| `mtl_snap_on` | nothing to do | vkr_stubs.c | present snapshots (DM_PRESENT_SNAP) are a Metal present-path option |
| `mtl_snap_acquire_wait_timeout` | partial | vkr_stubs.c | no display yet: the answer of an offscreen replay |
| `mtl_present_screen_ready` | partial | vkr_stubs.c | no display yet: the answer of an offscreen replay |
| `mtl_tex_init` | implemented | vkr_tex.c |  |
| `mtl_tex_init_gl` | not yet | vkr_tex.c |  |
| `mtl_tex_release` | implemented | vkr_tex.c |  |
| `mtl_tex_pin` | implemented | vkr_tex.c |  |
| `mtl_tex_unpin` | implemented | vkr_tex.c |  |
| `mtl_pkg_stats` | nothing to do | vkr_stubs.c | a Metal replay statistic: reads zero |
| `mtl_spare_stats` | nothing to do | vkr_stubs.c | a Metal replay statistic: reads zero |
| `mtl_cpu_tex_count` | nothing to do | vkr_stubs.c | a Metal replay statistic: reads zero |
| `mtl_pkg_edge_skips` | nothing to do | vkr_stubs.c | a Metal replay statistic: reads zero |
| `mtl_pkg_edge_stats` | nothing to do | vkr_stubs.c | a Metal replay statistic: reads zero |
| `mtl_pkg_miss` | nothing to do | vkr_stubs.c | a Metal replay statistic: reads zero |
| `mtl_upload_ns_take` | nothing to do | vkr_stubs.c | a Metal replay statistic: reads zero |
| `mtl_upload_gpu_ns_take` | nothing to do | vkr_stubs.c | a Metal replay statistic: reads zero |
| `mtl_create_stats` | nothing to do | vkr_stubs.c | a Metal replay statistic: reads zero |
| `mtl_read_texels` | implemented | vkr_tex.c |  |
| `mtl_reg_tex` | implemented | vkr_tex.c |  |
| `mtl_reg_tex_gone` | nothing to do | vkr_tex.c | capture replay only (nvn_replay.m) |
| `mtl_reg_image` | implemented | vkr_tex.c |  |
| `mtl_tex_cpu_written` | implemented | vkr_tex.c |  |
| `mtl_tex_linear_cpu_written` | implemented | vkr_tex.c |  |
| `mtl_tex_write_subregion` | nothing to do | vkr_tex.c | WriteTexels writes the guest storage (hle_nvn.c write_region_bl) and marks the texture; the next use uploads it |
| `mtl_wt_stats` | nothing to do | vkr_stubs.c | a Metal replay statistic: reads zero |
| `mtl_tex_movie_write` | nothing to do | vkr_tex.c | movies take WriteTexels' path |
| `mtl_tex_movie_active` | nothing to do | vkr_tex.c | as mtl_tex_movie_write: no movie textures of their own |
| `mtl_tex_movie_drop` | nothing to do | vkr_tex.c | as mtl_tex_movie_write |
| `mtl_tex_gpu_written` | implemented | vkr_tex.c |  |
| `mtl_tex_storage_cpu_written` | nothing to do | vkr_tex.c | storage ownership is mtl_tex_cpu_written's mark: the next use uploads |
| `mtl_tex_gpu_owned` | implemented | vkr_tex.c |  |
| `mtl_tex_cpu_rewritten` | implemented | vkr_tex.c |  |
| `mtl_reg_samp` | implemented | vkr_tex.c |  |
| `mtl_prog_release` | nothing to do | vkr_shader.c | programs stay compiled by serial |
| `mtl_prog_unpin` | nothing to do | vkr_shader.c | as mtl_prog_release |
| `mtl_sub_stream_on` | nothing to do | vkr_stubs.c | one command buffer per submission |
| `mtl_prog_snapshot_pin` | implemented | vkr_shader.c |  |
| `mtl_prog_snapshot` | implemented | vkr_shader.c |  |
| `mtl_prog_prefetch` | partial | vkr_shader.c | modules load at first bind, not in the background |
| `mtl_prog_forget` | nothing to do | vkr_shader.c | queue bindings hold the program by serial |

### Device features

| Probe key | Need | Use |
|---|---|---|
| `api_version` | required | Vulkan 1.3: the core features below |
| `vk13.dynamicRendering` | required | render passes begin and end where the record stream changes render targets; no VkRenderPass or framebuffer objects |
| `vk13.synchronization2` | required | vkCmdPipelineBarrier2 and vkQueueSubmit2 |
| `vk12.timelineSemaphore` | required | one timeline semaphore counts submissions: the fence values of mtl_sub_commit / mtl_wait |
| `vk13.maintenance4` | optional | not used yet |
| `feature.independentBlend` | wanted | NVN blend state per color target (without it every target takes target 0's blend) |
| `feature.dualSrcBlend` | wanted | NVN blend factors SRC1_* (NVN_BLEND_FUNC_SRC1_COLOR...) |
| `feature.logicOp` | wanted | NVN color state logic ops (ColorStateSetLogicOp) |
| `feature.depthClamp` | wanted | SetDepthClamp |
| `feature.fillModeNonSolid` | wanted | polygon modes POINT and LINE |
| `feature.depthBounds` | wanted | SetDepthBounds (the Adreno 740 has it; lavapipe does not) |
| `feature.depthBiasClamp` | wanted | the clamp of SetPolygonOffsetClamp |
| `feature.samplerAnisotropy` | wanted | sampler anisotropy |
| `feature.wideLines` | optional | SetLineWidth above 1 |
| `vk12.samplerMirrorClampToEdge` | wanted | wrap modes MIRROR_CLAMP and MIRROR_CLAMP_TO_EDGE (without it MIRRORED_REPEAT) |
| `feature.textureCompressionASTC_LDR` | wanted | ASTC textures as they are stored (Switch 2 games use them; the Adreno 740 has them) |
| `feature.textureCompressionBC` | optional | BC1-7 textures as they are stored; without it BC1-5 and BC7 are decoded on the CPU at upload (vkr_bc.c; DM_VK_BC=cpu forces it), BC6H is not drawn |
| `feature.tessellationShader` | wanted | tessellation, native: patch draws with the program's hull and domain shaders (without it they are not drawn) |
| `ext.VK_EXT_transform_feedback` | wanted | transform feedback, native (BeginTransformFeedback..., DrawTransformFeedback, TF_PRIMITIVES_WRITTEN counters); without it captures are not made |
| `feature.multiViewport` | wanted | viewports and scissors past the first (SetViewports / SetScissors with first + count > 1) |
| `ext.VK_EXT_external_memory_host` | wanted | memory pools on the guest's own pages, zero-copy (DM_VK_POOL=import); without it the copy backing |
| `limit.minImportedHostPointerAlignment` | wanted | pools whose range is not aligned to it fall back to the copy backing |
| `dcc.depthClipControl` | wanted | NVN's default depth mode (near = -w) as the device's own clip space; without it the shaders' DMSH_VK_SPEC_DEPTH_GL rewrite |
| `ext.VK_KHR_index_type_uint8` | wanted | NVN_INDEX_TYPE_UNSIGNED_BYTE index buffers (or VK_EXT_index_type_uint8) |
| `cbc.customBorderColors` | wanted | sampler border colors other than the three Vulkan has (with customBorderColorWithoutFormat; without them the nearest of the three) |
| `vk12.samplerFilterMinmax` | wanted | sampler reduction modes MIN and MAX (without it the average) |
| `vk12.drawIndirectCount` | wanted | indirect-count multi-draws (MultiDrawArrays / MultiDrawElementsIndirectCount) as vkCmdDraw*IndirectCount; without it they are not drawn |
| `feature.multiDrawIndirect` | optional | enabled when offered (indirect draws of more than one record) |
| `feature.drawIndirectFirstInstance` | wanted | a base instance in an indirect draw's record |
| `vk12.hostQueryReset` | wanted | a submission's occlusion query pool is reset on the host once it completed (Vulkan 1.2 requires it); without it SAMPLES_PASSED reports 0 |
| `feature.geometryShader` | wanted | geometry shaders, native (without it a program with one is not drawn) |
| `feature.fragmentStoresAndAtomics` | wanted | pixel shaders that write storage buffers or images |
| `feature.vertexPipelineStoresAndAtomics` | wanted | vertex, tessellation and geometry shaders that write storage buffers or images |
| `feature.shaderStorageImageReadWithoutFormat` | wanted | storage images the translator declares with no format, read |
| `feature.shaderStorageImageWriteWithoutFormat` | wanted | storage images the translator declares with no format, written |
| `feature.shaderStorageImageExtendedFormats` | wanted | storage images of the extended formats (RG16F, R11G11B10F...) |
| `feature.pipelineStatisticsQuery` | wanted | the pipeline statistics counters (INPUT_VERTICES ... CLIPPER_OUTPUT_PRIMITIVES); without it they report 0 |
| `feature.occlusionQueryPrecise` | wanted | SAMPLES_PASSED counters as sample counts; without it a report may read 1 for any number of samples |

<!-- vkr_coverage.py: generated to here -->
