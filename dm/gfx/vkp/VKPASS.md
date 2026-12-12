# Guest Vulkan on Linux and Android: the pass-through layer

`dm/gfx/vkp` answers the Vulkan entry points a game imports when it renders with Vulkan on the console, on a host with a real Vulkan driver (an Android phone; Linux). On Apple platforms [`dm/gfx/vk/hle_vk.m`](../vk/hle_vk.m) implements the same entry points on Metal, translating SPIR-V offline; here the device speaks Vulkan, so most calls go straight to the driver with the guest's own structures, and this layer keeps only what the console's driver does differently. The games that use it are those whose graphics API is Vulkan in the [games table](../../games/README.md#games) (Hades, Minecraft, Super Mario Galaxy and others).

This is a first slice: instance and device, memory, resources, pipelines, descriptors, command buffers, the queue, synchronization and the console's window system work and are tested on Mesa's lavapipe. No game has run on it, and nothing has run on a phone (see [Unverified](#unverified)). The tables at the end are written by [`vkp_coverage.py`](vkp_coverage.py) from the code.

## Layout

Its own directory, which no Apple build globs (`dm/host/Makefile` takes `dm/gfx`, `dm/gfx/nvn`, `dm/gfx/tex`, `dm/gfx/vk` and `dm/gfx/gl` by wildcard; [`vkp.h`](vkp.h) stops an Apple compile with an error).

| File | What |
|---|---|
| [`vkp.h`](vkp.h) | the internal interface: the registration macros (`VKP`, `VKPB`), the driver entry points this layer calls (`VP`, loaded from the shared device), the dispatchable-handle wrappers, memory, queue and window-system interfaces |
| [`vkp_dev.c`](vkp_dev.c) | instance, physical device and device as the guest sees them (a Tegra X1's identity on the shared device), the core feature table `k_feats`, extensions, `vkGet{Instance,Device}ProcAddr` |
| [`vkp_mem.c`](vkp_mem.c) | device memory with guest-visible pages below 2^39 and its two backings (import, copy), buffers, images, their memory requirements and binding |
| [`vkp_obj.c`](vkp_obj.c) | views, samplers, descriptor set layouts, pools, sets and update templates, pipeline layouts, render passes, framebuffers, shader modules, pipeline caches, pipelines |
| [`vkp_cmd.c`](vkp_cmd.c) | command pools and command buffers (wrapped: they are dispatchable), every `vkCmd*` |
| [`vkp_queue.c`](vkp_queue.c) | the queue (submissions, the layer's timeline), fences, semaphores, events, queries, the copy backing's synchronization points |
| [`vkp_wsi.c`](vkp_wsi.c) | `VK_NN_vi_surface` and the swapchain, presented through the Vulkan replay's swapchain on the front end's window, else to the offscreen screen |
| [`vkp_coverage.py`](vkp_coverage.py) | the coverage tables below; `--check` in the Linux tests |

## How a game reaches Vulkan (the survey)

- **Imports, not a loader.** A Vulkan game's `main` imports `vk*` functions; on the console they resolve to the Vulkan loader (`subsdk0`) and NVIDIA's driver (`subsdk1`). The host loads neither: the loader binds each import by name to the host's import table (`hle.h` `swhle`, collected by `DM_REGISTER`), where `hle_vk.m` registers its functions with `VK(name, ret, params)` (on the guest's stack) and `VKB(...)` (on the thread's big host stack, `hle_bigstack.c`). `vkGetInstanceProcAddr` and `vkGetDeviceProcAddr` look names up in the same table, retrying a name that ends in `KHR` without it (extensions promoted to core). A game that finds the loader through `nn::ro::LookupSymbol` (Minecraft) reaches the same table ([Vulkan functions looked up by name](../../../docs/reference/rendering.md#vulkan-functions-looked-up-by-name)). This layer registers the same names in the same table: on Linux and Android a Vulkan game's imports resolve here with no change to the loader.
- **180 entry points** are hooked by `hle_vk.m` (153 `VK`, 27 `VKB`), Vulkan 1.0 and 1.1 core plus `VK_KHR_surface`, `VK_NN_vi_surface`, `VK_KHR_swapchain`, `VK_KHR_get_surface_capabilities2`, `VK_EXT_debug_report`, `VK_EXT_extended_dynamic_state` (as `EXT` names), `VK_KHR_push_descriptor`, and two Vulkan 1.3 functions Minecraft calls (`vkCmdPipelineBarrier2`, `vkGetDeviceQueue2` is 1.1). By group: instance, physical and logical device 28; memory, buffers and images 19; views, samplers, descriptors, render passes, shaders and pipelines 32; command pools and buffers with every command 69; queue and synchronization 19; window system 13.
- **The device the console reports** (`hle_vk.m`): Vulkan 1.1, vendor `0x10de`, device `0x92ba` "NVIDIA Tegra X1 (nvgpu)", one queue family with 16 queues, three memory types on one 3 GB heap (device-local; device-local, host-visible, coherent; the same and cached), instance extensions surface, VI surface, `get_physical_device_properties2`, `get_surface_capabilities2`; device extensions swapchain, descriptor update template, maintenance1, get memory requirements 2, dedicated allocation, bind memory 2, extended dynamic state, 4444 formats, image format list, push descriptor.
- **The window.** `vkCreateViSurfaceNN` takes the `nn::vi` layer's window; the surface is 1280x720 handheld or 1920x1080 docked (`dm_opmode`), 2 to 4 images, identity or inherit transform (Super Mario Galaxy asks for inherit), FIFO only, four 8-bit formats. `hle_vk.m` makes the swapchain's images itself and presents them through the NVN layer's present path (`mtl_present_ext`), with the vi layer crop (`dm_vi_layer_crop`, Super Mario Galaxy shows the top-left 1280x720 of a 1920x1080 swapchain handheld), pacing at `1 / mtl_fps_target()`, and `dm_guest_frame_tick` after each present; submits and presents run inside `dm_gfx_enter` / `dm_gfx_leave`, the gate `dm_gfx_suspend` closes.
- **What `hle_vk.m` does that is translation**, and is not needed here: SPIR-V to MSL offline (`dm/gfx/tools/vk_shaders.py`, its library under `<DM_MSL_DIR>/vk/` found by the hash of each module, the profile key `vk_shaders`), its descriptor and vertex slot remapping, command recording and replay into Metal encoders, Metal resource hazards, its own formats table. A pass-through needs no shader library, so a Vulkan game's Android build needs no `vk_shaders.py` output; `DM_VK_CAPTURE`, `vk_capture.tsv` and `vk_capture_route` (capturing SPIR-V a game generates at run time, for the offline translation) are not needed either.
- **What is not translation, and so a pass-through still does:**
  - *Dispatchable handles.* `VkInstance`, `VkPhysicalDevice`, `VkDevice`, `VkQueue` and `VkCommandBuffer` are pointers whose first word is where a loader keeps its dispatch table; the guest holds this layer's (first word zero) and the layer unwraps them. The non-dispatchable handles are the driver's, passed through, except command pools (wrapped, to own their command buffers' wrappers), device memory (`vkp_mem`), surfaces and swapchains (the layer's own).
  - *The device the guest is told about*: the console's identity, version, queue family and memory types, over the host's limits and formats (the code compiled for the console is what runs, so what the host can do is what it is told, where the console and the host agree).
  - *Guest memory.* A mapped pointer must be in the guest's address space: a Switch maps below 2^39 and a game may pack a pointer into 39 bits ([memory.md](../../../docs/reference/memory.md)), while a Linux driver maps near the top of a 47-bit space. The same zero-copy question as NVN pools ([vkr_pool.c](../vkr/vkr_pool.c)): below.
  - *NVIDIA's features a phone lacks.* Adreno 740 (the target phone) has no BC texture compression, which the console's games use for most textures; the replay decodes BC on the CPU for NVN (`vkr_bc.c`), the pass-through refuses a BC image with a red line for now. Features the console reports that the shared device does not enable (below) are not reported; extensions the console offers that the shared device lacks (push descriptors) are not offered.
  - *Pipeline caches.* A cache the game saved on the console has NVIDIA's header: dropped, as a driver should ignore it but not every one does.
  - *Diagnostics.* `DM_VK_LOG` logs the layer's details; DM_CTL `shot` and `DM_NVN_SHOT` are the replay's and not served for guest Vulkan yet (one red line).
  - *Frame pacing.* FIFO on the front end's swapchain, and the replay's pacing before an acquire for a period longer than a refresh (`vkr_swap_acquire`); `mtl_fps_target` is 60 on Linux and Android (`vkr_stubs.c`).
  - *Per-game profile keys.* None are read by this layer: `vk_shaders`, `vk_capture.tsv` and `vk_capture_route` serve the Metal translation.

## Design

- **One device, the replay's.** `vkr_init` (dm/gfx/vkr) makes the instance, picks the physical device, and makes the only `VkDevice` and queue (Vulkan 1.3, dynamic rendering, synchronization2, timeline semaphores, with the features of its table enabled when offered). The guest's `vkCreateInstance` and `vkCreateDevice` make wrappers over them; a host built for a game whose programs use both NVN and Vulkan (3D All-Stars) has one device. This layer loads its own table of driver entry points (`VP`) from that device, so it does not depend on which ones the replay loads.
- **What the guest is told** is the console's device, cut to what the shared device can do: a core feature is reported when the console reports it, the replay's `vkr_device.c` enables it (its `on.<feature> =` lines) and the device offers it (`k_feats`; `vkp_coverage.py --check` fails when the table claims a feature `vkr_device.c` does not enable). Limits and format properties are the host's; `maxViewports` is 1 without `multiViewport`; properties2 chains go to the driver and the core part is replaced. Extensions whose functionality is core on the shared device are offered and their suffixed names reach the core functions; push descriptors and the 4444 formats follow what the device has.
- **Memory.** Device-local memory (type 0, which a game does not map) is the driver's own allocation with the guest's chain. Host-visible memory (types 1 and 2) gets pages below 2^39 (`vkp_guest_pages`: the C library's mapping when it is low enough, else the lowest free place from 2^38 with `MAP_FIXED_NOREPLACE`) behind one interface (`vkp_backing`) with two backings, chosen by `DM_VK_POOL` as `vkr_pool.c` chooses a pool's (the choice waits on a phone test, so both work and both are tested):
  - **import** (`VK_EXT_external_memory_host`): the pages are imported as the driver's memory, zero-copy and coherent both ways. Every guest buffer is made importable (`VkExternalMemoryBufferCreateInfo`), since a buffer is made before the memory it is bound to is known. An allocation the driver refuses is copied (one line).
  - **copy**: the driver's own host-visible memory (cached first) beside the pages. Before a guest submission, once every earlier one completed (the layer's timeline), the GPU's writes are merged into the pages and the pages copied in; when the game can learn that work completed (a fence it waits for or reads, `vkQueueWaitIdle`, `vkDeviceWaitIdle`, an event or a query result, `vkInvalidateMappedMemoryRanges`) the bytes the GPU changed since the copy-in are merged back byte by byte against a snapshot, so a CPU write made meanwhile to other bytes is kept. Only memory the game has mapped is copied. The cost is two copies of all mapped memory per submission: a fallback.
  - Images: an optimal-tiling image bound to host-visible guest memory (and every image under import) gets device memory of its own, since an image's bytes are opaque to the game and cannot live in a copied range; a linear image under the copy backing binds to the copy's memory, under import it gets its own memory with a red line (its CPU writes do not reach it).
- **The queue.** Every queue the guest gets is the shared queue; this layer's uses of it are serialized by its lock (`g_vkp_qmu`), and every submission ends with a batch that signals the layer's timeline semaphore, so "work up to here completed" is one number. Each guest fence remembers the timeline value of the submission it was given to: lavapipe reports a fence signaled before the counter of a semaphore signaled in the same submission reads the new value, so the copy backing waits for the fence's value rather than reading the counter.
- **The window.** Surfaces and swapchains are the layer's; the swapchain's images are real images (the guest's usage plus transfer source) with memory of their own. An acquire takes an image the game does not hold and signals the game's semaphore and fence by a submission after the copy of that image's last present (a signal's scope is every command submitted before it). A present is one submission of the layer's own that waits for the game's semaphores and copies the image into the replay's swapchain image (`vkr_swap_acquire`, `vkr_swap_record` with the vi layer crop, `vkr_swap_present`: the replay's placement, letterbox and shape), or with no window copies it to host memory (the offscreen screen, read back lazily). `dm_gfx_enter` / `dm_gfx_leave` around it and `dm_guest_frame_tick` after it, as `hle_vk.m`.
- **Unhandled entry points** log one `[RED] ` line each at their first call and return an error (`VK_ERROR_FEATURE_NOT_PRESENT`), or for a `vkCmd*` record nothing; a partial one logs one red line per gap it meets. The allocation callbacks a game passes are never called (the driver's own allocator is used).
- **Big stacks.** Entry points that reach the driver beyond recording a command (creation, submission, waits, presents) are `VKPB`: the guest calls a stub that moves to the thread's big host stack (`dm_bigstack_enter`, as `HLE_FORCE` stubs), since a guest stack can be 8 KB and a driver's pipeline compile is not; `vkCmd*` run on the guest's stack, as in `hle_vk.m`.

### Sharing with vkr

The pass-through adds no file to `dm/gfx/vkr` and changes none: it calls the replay through [`vkr.h`](../vkr/vkr.h) only (`vkr_init` and `g_vk`, `vkr_mem_type`, `vkr_buffer_make`, `vkr_swap_acquire` / `vkr_swap_record` / `vkr_swap_finish_layout` / `vkr_swap_present`, `vkr_present_has_surface`, `vkr_present_wants_readback`, `vkr_present_shape_note`, `vkr_log`). Another change to vkr's internals (tessellation, transform feedback, formats) was in progress while this was written, so nothing was factored out of vkr's files; the costs of that, and the factoring that removes them, which is mechanical and should be done once that work has landed:

| Now | Cost | Proposed factoring |
|---|---|---|
| The shared device is made by `vkr_init` with vkr's feature table | the guest is told only of features vkr enables (imageCubeArray, shaderClipDistance, shaderCullDistance, largePoints, shaderInt16 and others the console reports are 0) | a weak hook `vkr_device_extend(VkPhysicalDeviceFeatures *on, const char **ext, uint32_t *n)` called in `vkr_device.c` before `vkCreateDevice`, which `vkp_dev.c` defines to enable every console feature the device offers, and `VK_KHR_push_descriptor` |
| Two queue locks: vkr's `g_queue_mu` (static in `vkr_submit.c`) and `g_vkp_qmu` | if both layers run in one process, they can submit at once (two threads on one `VkQueue`); `vkr_front_surface_lost` (the UI thread) waits for the replay's last fence only, not for a pending pass-through present | `pthread_mutex_t *vkr_queue_mutex(void)` exported, used by both; `vkr_present.c` `surface_drop` waiting for an idle queue under it |
| The present acquire ring's fences are vkr's (`vkr_swap_present(f, fence, mu)` keeps a vkr fence per slot) | `vkp_wsi.c` passes 0 and waits itself for the submission of three presents ago (the ring is at least four slots) | a completion callback or a `VkFence` per slot in `vkr_present.c` instead of a vkr fence number |
| The shot queue (`DM_NVN_SHOT`, DM_CTL `shot`), the present progress (`mtl_present_progress`) and the offscreen screen (`vkr_screen`) are vkr's, static in `vkr_submit.c` | not served for guest Vulkan (a red line); the pass-through has its own offscreen screen (`vkp_screen`) | the present's readback and shot code moved to a function of `vkr_present.c` taking an image, its format and a completion, which both layers call |
| `vkr_swap_record` takes a `vkr_tex` | the pass-through fills a zeroed `vkr_tex` with an image and a size | `vkr_swap_record_image(cb, f, VkImage, w, h, crop, flip, to_src)`, the `vkr_tex` form calling it |

## Build and test (Linux, no phone)

The host: `dm/host/Makefile.linux` compiles every `dm/gfx/vkp/*.c` with the replay (`GFX=vk`, the default) for every profile, as the Mac Makefile links `hle_vk.m` for every profile; with `GFX=null` a Vulkan game's imports have no host implementation.

```
make -C dm/host -f Makefile.linux GAME=<base game title ID> [TARGET=android]
make -C dm/gfx/tests -f Makefile.linux GAME=<base game title ID> check        # the replay's tests, then check-vkp
make -C dm/gfx/tests -f Makefile.linux GAME=<base game title ID> check-vkp    # the pass-through's alone
python3 dm/gfx/vkp/vkp_coverage.py [--check | --write]
```

`check-vkp` runs [`t_vk_pass`](../tests/linux/t_vk_pass.c), a "guest" that finds `vkGetInstanceProcAddr` in the import table and reaches everything through it, once per backing (`DM_VK_POOL=import`, `copy`), then both again under the Khronos validation layer when it is installed (`VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation`; any validation message fails; not under qemu), then `vkp_coverage.py --check`. It checks the device the guest is told about; mapped memory below 2^39 at a stable address with the backing asked for; buffer copies between buffers in mapped memory seen by the CPU after the fence, a CPU write made meanwhile to other bytes kept, a CPU write between submissions seen by the GPU; a render pass drawing a triangle from a vertex buffer in mapped memory coloured from a uniform buffer through a descriptor set; an optimal image bound to host-visible memory; a compute dispatch on a storage buffer in mapped (cached) memory, seen after an idle wait; events, timestamps, a pipeline cache from another device and from this one, an entry point not done (an error, no crash), the lookup's `KHR` fallback; the VI surface and its swapchain, a present with no window (the offscreen screen), presents to a window (a headless surface as the front end's, read back from the replay's swapchain image), an acquire with every image held. Its shaders are GLSL in `dm/gfx/tests/linux/vkp/`, compiled by `glslangValidator` at build time.

## What a Vulkan game would meet first

In the order a boot would meet them; none has been seen with a game, they are read from the code and the game notes:

1. **BC textures on the phone.** Adreno 740 has no `textureCompressionBC`; the console's games use BC for most textures. `vkCreateImage` refuses a BC image with a red line, so the game fails or draws without textures. Next: make such an image in the uncompressed format `vkr_bc_target` names, and decode in `vkCmdCopyBufferToImage` from a BC source (`vkr_bc_decode`, the replay's CPU decoder), with the format properties and image format queries answering for BC as the console does. (Lavapipe has BC, so the test does not reach this.)
2. **Features the console reports and the shared device does not enable** (the table below): a game that enables one gets a red line and the device without it; a shader that uses its capability fails to make a pipeline. Next: the `vkr_device_extend` factoring above.
3. **Push descriptors** (`VK_KHR_push_descriptor`, offered by the console): not offered, so a game that needs it finds it missing in `vkEnumerateDeviceExtensionProperties`. Next: enable it on the shared device (Adreno has it) and pass `vkCmdPushDescriptorSetKHR` through.
4. **NVN and Vulkan in one process**: two queue locks (above). (3D All-Stars has both, in different programs; its Vulkan program, Galaxy, is 32-bit ARM, which this slice has not considered.)
5. **Throughput of the copy backing**, if the phone's driver refuses host-pointer import: two copies of all mapped memory at every submission, and a full compare at every merge.
6. **Shots and the present progress** for guest Vulkan (`DM_NVN_SHOT`, DM_CTL `shot`, `ListFrameHistory`): the factoring of the present's readback above.

## Unverified

- No Vulkan game has run on this layer (only on Metal, through `hle_vk.m`); no phone has run it. Everything above is tested on Mesa's lavapipe (x86_64), with the validation layer.
- Whether Adreno 740 imports host pointers for buffers of every use (`VK_EXT_external_memory_host` is listed; the replay's pools have the same open question), and whether its driver accepts pages placed below 2^39.
- The arm64 big-stack stubs (`VKPB`): compiled and linked into `dmhost` for Linux and Android, not run with a guest; the x86_64 test build calls the implementations directly (`VKP_DIRECT_ENTRY`). The arm64 test binary (`ARCH=aarch64 … all-bin`) builds; it has not been run under qemu (`check-qemu`), which needs the arm64 Vulkan root `arm64_vk_sysroot.sh` makes.
- The console's feature set: `k_feats`'s `console` column is assumed (every core feature of NVIDIA's Maxwell drivers but the sparse ones); no console report has been read.
- Presenting to an Android window: the replay's swapchain code is the one its Android front end uses, driven here on a headless surface only.
- Packing: `scripts/build_ipa_from_nsp.py --platform android` packs a Vulkan game with no shader stage and no `shaders/` folder ([Android output](../../../docs/development.md#android-output)); checked only with synthetic modules for a Vulkan game's profile (`dm/tools/tests/test_nsp_android.py`, `VulkanGame`), never with a game's files.

## Coverage

<!-- vkp_coverage.py: generated from here -->
180 entry points hooked by hle_vk.m; on the pass-through: 114 PASS, 58 OWN, 5 PARTIAL, 3 TODO.

#### Instance, physical device, device (`vkp_dev.c`)

| Entry point | State | Gap |
|---|---|---|
| `vkEnumerateInstanceVersion` | OWN |  |
| `vkEnumerateInstanceLayerProperties` | OWN |  |
| `vkEnumerateInstanceExtensionProperties` | OWN |  |
| `vkCreateInstance` | OWN |  |
| `vkDestroyInstance` | OWN |  |
| `vkCreateDebugReportCallbackEXT` | OWN |  |
| `vkDestroyDebugReportCallbackEXT` | OWN |  |
| `vkDebugReportMessageEXT` | OWN |  |
| `vkEnumeratePhysicalDevices` | OWN |  |
| `vkGetPhysicalDeviceProperties` | OWN |  |
| `vkGetPhysicalDeviceProperties2` | OWN |  |
| `vkGetPhysicalDeviceFeatures` | OWN |  |
| `vkGetPhysicalDeviceFeatures2` | OWN |  |
| `vkGetPhysicalDeviceMemoryProperties` | OWN |  |
| `vkGetPhysicalDeviceMemoryProperties2` | OWN |  |
| `vkGetPhysicalDeviceQueueFamilyProperties` | OWN |  |
| `vkGetPhysicalDeviceFormatProperties` | PASS |  |
| `vkGetPhysicalDeviceImageFormatProperties` | PASS |  |
| `vkGetPhysicalDeviceImageFormatProperties2` | PARTIAL | external memory handle types are refused (the layer imports none of the guest's) |
| `vkGetImageSparseMemoryRequirements` | OWN |  |
| `vkEnumerateDeviceLayerProperties` | OWN |  |
| `vkEnumerateDeviceExtensionProperties` | OWN |  |
| `vkCreateDevice` | PARTIAL | no device of its own: the shared device (vkr's); features and extensions it lacks are dropped with a red line, not refused |
| `vkDestroyDevice` | OWN |  |
| `vkGetDeviceQueue` | OWN |  |
| `vkGetDeviceQueue2` | OWN |  |
| `vkGetInstanceProcAddr` | OWN |  |
| `vkGetDeviceProcAddr` | OWN |  |

#### Memory, buffers, images (`vkp_mem.c`)

| Entry point | State | Gap |
|---|---|---|
| `vkAllocateMemory` | OWN |  |
| `vkFreeMemory` | OWN |  |
| `vkMapMemory` | OWN |  |
| `vkUnmapMemory` | OWN |  |
| `vkFlushMappedMemoryRanges` | OWN |  |
| `vkInvalidateMappedMemoryRanges` | OWN |  |
| `vkCreateBuffer` | PASS |  |
| `vkDestroyBuffer` | PASS |  |
| `vkGetBufferMemoryRequirements` | OWN |  |
| `vkGetBufferMemoryRequirements2` | OWN |  |
| `vkBindBufferMemory` | OWN |  |
| `vkBindBufferMemory2` | OWN |  |
| `vkCreateImage` | PARTIAL | a BC image on a device without BC is refused (no decode on upload yet); no format is substituted |
| `vkDestroyImage` | PASS |  |
| `vkGetImageMemoryRequirements` | OWN |  |
| `vkGetImageMemoryRequirements2` | OWN |  |
| `vkGetImageSubresourceLayout` | PASS |  |
| `vkBindImageMemory` | OWN |  |
| `vkBindImageMemory2` | OWN |  |

#### Views, samplers, descriptors, render passes, shaders, pipelines (`vkp_obj.c`)

| Entry point | State | Gap |
|---|---|---|
| `vkResetDescriptorPool` | PASS |  |
| `vkAllocateDescriptorSets` | PASS |  |
| `vkFreeDescriptorSets` | PASS |  |
| `vkUpdateDescriptorSets` | PASS |  |
| `vkCreateDescriptorUpdateTemplate` | PARTIAL | push-descriptor templates are refused (VK_KHR_push_descriptor is not on the shared device) |
| `vkDestroyDescriptorUpdateTemplate` | PASS |  |
| `vkUpdateDescriptorSetWithTemplate` | PASS |  |
| `vkCreatePipelineCache` | OWN |  |
| `vkDestroyPipelineCache` | PASS |  |
| `vkGetPipelineCacheData` | PASS |  |
| `vkMergePipelineCaches` | PASS |  |
| `vkCreateGraphicsPipelines` | PASS |  |
| `vkCreateComputePipelines` | PASS |  |
| `vkDestroyPipeline` | PASS |  |
| `vkCreateBufferView` | PASS |  |
| `vkDestroyBufferView` | PASS |  |
| `vkCreateImageView` | PASS |  |
| `vkDestroyImageView` | PASS |  |
| `vkCreateSampler` | PASS |  |
| `vkDestroySampler` | PASS |  |
| `vkCreateDescriptorSetLayout` | PASS |  |
| `vkDestroyDescriptorSetLayout` | PASS |  |
| `vkCreateDescriptorPool` | PASS |  |
| `vkDestroyDescriptorPool` | PASS |  |
| `vkCreatePipelineLayout` | PASS |  |
| `vkDestroyPipelineLayout` | PASS |  |
| `vkCreateRenderPass` | PASS |  |
| `vkDestroyRenderPass` | PASS |  |
| `vkCreateFramebuffer` | PASS |  |
| `vkDestroyFramebuffer` | PASS |  |
| `vkCreateShaderModule` | PASS |  |
| `vkDestroyShaderModule` | PASS |  |

#### Command pools and command buffers (`vkp_cmd.c`)

| Entry point | State | Gap |
|---|---|---|
| `vkCreateCommandPool` | OWN |  |
| `vkDestroyCommandPool` | OWN |  |
| `vkResetCommandPool` | PASS |  |
| `vkAllocateCommandBuffers` | OWN |  |
| `vkFreeCommandBuffers` | OWN |  |
| `vkBeginCommandBuffer` | PASS |  |
| `vkEndCommandBuffer` | PASS |  |
| `vkResetCommandBuffer` | PASS |  |
| `vkCmdBeginRenderPass` | PASS |  |
| `vkCmdNextSubpass` | PASS |  |
| `vkCmdEndRenderPass` | PASS |  |
| `vkCmdBindPipeline` | PASS |  |
| `vkCmdBindDescriptorSets` | PASS |  |
| `vkCmdPushDescriptorSetKHR` | TODO | VK_KHR_push_descriptor is not offered (the shared device does not enable it) |
| `vkCmdPushDescriptorSetWithTemplateKHR` | TODO | VK_KHR_push_descriptor is not offered (the shared device does not enable it) |
| `vkCmdPushConstants` | PASS |  |
| `vkCmdBindVertexBuffers` | PASS |  |
| `vkCmdBindVertexBuffers2EXT` | PASS |  |
| `vkCmdBindIndexBuffer` | PASS |  |
| `vkCmdSetViewport` | PASS |  |
| `vkCmdSetScissor` | PASS |  |
| `vkCmdSetViewportWithCountEXT` | PASS |  |
| `vkCmdSetScissorWithCountEXT` | PASS |  |
| `vkCmdSetCullModeEXT` | PASS |  |
| `vkCmdSetFrontFaceEXT` | PASS |  |
| `vkCmdSetPrimitiveTopologyEXT` | PASS |  |
| `vkCmdSetDepthTestEnableEXT` | PASS |  |
| `vkCmdSetDepthWriteEnableEXT` | PASS |  |
| `vkCmdSetDepthCompareOpEXT` | PASS |  |
| `vkCmdSetDepthBoundsTestEnableEXT` | PASS |  |
| `vkCmdSetStencilTestEnableEXT` | PASS |  |
| `vkCmdSetStencilOpEXT` | PASS |  |
| `vkCmdSetBlendConstants` | PASS |  |
| `vkCmdSetDepthBias` | PASS |  |
| `vkCmdSetLineWidth` | PASS |  |
| `vkCmdSetDepthBounds` | PASS |  |
| `vkCmdSetDeviceMask` | PASS |  |
| `vkCmdSetStencilCompareMask` | PASS |  |
| `vkCmdSetStencilWriteMask` | PASS |  |
| `vkCmdSetStencilReference` | PASS |  |
| `vkCmdDraw` | PASS |  |
| `vkCmdDrawIndexed` | PASS |  |
| `vkCmdDrawIndirect` | PASS |  |
| `vkCmdDrawIndexedIndirect` | PASS |  |
| `vkCmdDispatch` | PASS |  |
| `vkCmdDispatchIndirect` | PASS |  |
| `vkCmdDispatchBase` | PASS |  |
| `vkCmdCopyBuffer` | PASS |  |
| `vkCmdCopyImage` | PASS |  |
| `vkCmdCopyBufferToImage` | PASS |  |
| `vkCmdCopyImageToBuffer` | PASS |  |
| `vkCmdBlitImage` | PASS |  |
| `vkCmdResolveImage` | PASS |  |
| `vkCmdFillBuffer` | PASS |  |
| `vkCmdUpdateBuffer` | PASS |  |
| `vkCmdClearAttachments` | PASS |  |
| `vkCmdClearColorImage` | PASS |  |
| `vkCmdClearDepthStencilImage` | PASS |  |
| `vkCmdPipelineBarrier` | PASS |  |
| `vkCmdPipelineBarrier2` | PASS |  |
| `vkCmdSetEvent` | PASS |  |
| `vkCmdResetEvent` | PASS |  |
| `vkCmdWaitEvents` | PASS |  |
| `vkCmdResetQueryPool` | PASS |  |
| `vkCmdBeginQuery` | PASS |  |
| `vkCmdEndQuery` | PASS |  |
| `vkCmdWriteTimestamp` | PASS |  |
| `vkCmdCopyQueryPoolResults` | PASS |  |
| `vkCmdExecuteCommands` | PASS |  |

#### Queue, fences, semaphores, events, queries (`vkp_queue.c`)

| Entry point | State | Gap |
|---|---|---|
| `vkQueueSubmit` | OWN |  |
| `vkQueueBindSparse` | TODO | no sparse residency is reported, so a game should not call it |
| `vkQueueWaitIdle` | OWN |  |
| `vkDeviceWaitIdle` | OWN |  |
| `vkCreateFence` | PASS |  |
| `vkDestroyFence` | PASS |  |
| `vkResetFences` | PASS |  |
| `vkGetFenceStatus` | PASS |  |
| `vkWaitForFences` | PASS |  |
| `vkCreateSemaphore` | PASS |  |
| `vkDestroySemaphore` | PASS |  |
| `vkCreateEvent` | PASS |  |
| `vkDestroyEvent` | PASS |  |
| `vkGetEventStatus` | PASS |  |
| `vkSetEvent` | PASS |  |
| `vkResetEvent` | PASS |  |
| `vkCreateQueryPool` | PASS |  |
| `vkDestroyQueryPool` | PASS |  |
| `vkGetQueryPoolResults` | PASS |  |

#### Window system (VK_NN_vi_surface, VK_KHR_swapchain) (`vkp_wsi.c`)

| Entry point | State | Gap |
|---|---|---|
| `vkCreateViSurfaceNN` | OWN |  |
| `vkDestroySurfaceKHR` | OWN |  |
| `vkGetPhysicalDeviceSurfaceSupportKHR` | OWN |  |
| `vkGetPhysicalDeviceSurfaceCapabilitiesKHR` | OWN |  |
| `vkGetPhysicalDeviceSurfaceCapabilities2KHR` | OWN |  |
| `vkGetPhysicalDeviceSurfaceFormatsKHR` | OWN |  |
| `vkGetPhysicalDeviceSurfaceFormats2KHR` | OWN |  |
| `vkGetPhysicalDeviceSurfacePresentModesKHR` | OWN |  |
| `vkCreateSwapchainKHR` | OWN |  |
| `vkDestroySwapchainKHR` | OWN |  |
| `vkGetSwapchainImagesKHR` | OWN |  |
| `vkAcquireNextImageKHR` | OWN |  |
| `vkQueuePresentKHR` | PARTIAL | DM_NVN_SHOT and DM_CTL shot are not served; with several swapchains only the first waits for the semaphores; HDR and present modes other than FIFO are not followed |

#### Core features the guest is told of

A feature is reported when the console reports it, the shared device (vkr_device.c) enables it, and the device offers it.

| Feature | Console | Enabled by vkr |
|---|---|---|
| `robustBufferAccess` | yes | no |
| `fullDrawIndexUint32` | yes | no |
| `imageCubeArray` | yes | no |
| `independentBlend` | yes | yes |
| `geometryShader` | yes | yes |
| `tessellationShader` | yes | yes |
| `sampleRateShading` | yes | no |
| `dualSrcBlend` | yes | yes |
| `logicOp` | yes | yes |
| `multiDrawIndirect` | yes | yes |
| `drawIndirectFirstInstance` | yes | yes |
| `depthClamp` | yes | yes |
| `depthBiasClamp` | yes | yes |
| `fillModeNonSolid` | yes | yes |
| `depthBounds` | yes | yes |
| `wideLines` | yes | yes |
| `largePoints` | yes | no |
| `alphaToOne` | yes | no |
| `multiViewport` | yes | yes |
| `samplerAnisotropy` | yes | yes |
| `textureCompressionETC2` | yes | no |
| `textureCompressionASTC_LDR` | yes | yes |
| `textureCompressionBC` | yes | yes |
| `occlusionQueryPrecise` | yes | yes |
| `pipelineStatisticsQuery` | yes | yes |
| `vertexPipelineStoresAndAtomics` | yes | yes |
| `fragmentStoresAndAtomics` | yes | yes |
| `shaderTessellationAndGeometryPointSize` | yes | no |
| `shaderImageGatherExtended` | yes | no |
| `shaderStorageImageExtendedFormats` | yes | yes |
| `shaderStorageImageMultisample` | yes | no |
| `shaderStorageImageReadWithoutFormat` | yes | yes |
| `shaderStorageImageWriteWithoutFormat` | yes | yes |
| `shaderUniformBufferArrayDynamicIndexing` | yes | no |
| `shaderSampledImageArrayDynamicIndexing` | yes | no |
| `shaderStorageBufferArrayDynamicIndexing` | yes | no |
| `shaderStorageImageArrayDynamicIndexing` | yes | no |
| `shaderClipDistance` | yes | no |
| `shaderCullDistance` | yes | no |
| `shaderFloat64` | yes | no |
| `shaderInt64` | yes | no |
| `shaderInt16` | yes | no |
| `shaderResourceResidency` | no | no |
| `shaderResourceMinLod` | yes | no |
| `sparseBinding` | no | no |
| `sparseResidencyBuffer` | no | no |
| `sparseResidencyImage2D` | no | no |
| `sparseResidencyImage3D` | no | no |
| `sparseResidency2Samples` | no | no |
| `sparseResidency4Samples` | no | no |
| `sparseResidency8Samples` | no | no |
| `sparseResidency16Samples` | no | no |
| `sparseResidencyAliased` | no | no |
| `variableMultisampleRate` | yes | no |
| `inheritedQueries` | yes | no |

Enabled by vkr_device.c and not reported yet (k_feats shared = 0): `pipelineStatisticsQuery`.
<!-- vkp_coverage.py: generated to here -->
