# Android Phase 0 probes

Four command-line programs that answer the design questions for an Android port on Snapdragon 8 Gen 2 / Adreno 740 (Vulkan 1.3). Run them on the phone over adb. Each prints one fact per line (`name<TAB>value[<TAB>note]`) and ends with verdict lines. A non-zero exit means the probe itself could not run; a "no" verdict is a result, not a failure.

| Probe | Decides |
|---|---|
| `vk_pool` | Can a guest memory pool be a GPU buffer in place, as Metal's `newBufferWithBytesNoCopy` does today (`mtl_pool_add` in [nvn_mtl.h](../../gfx/nvn/nvn_mtl.h))? Path A: `VK_EXT_external_memory_host` on anonymous, memfd (with a second alias) and sub-range mappings. Path B: an `AHardwareBuffer` BLOB imported with `VK_ANDROID_external_memory_android_hardware_buffer`, its largest size, and whether its dma-buf fd can be mapped again at an address we choose. Verdicts `pool_host_pointer` and `pool_ahb`. |
| `vk_features` | What the driver offers for the NVN translation: features, Vulkan 1.1–1.3 feature structs, the extensions we care about, format support, limits, memory heaps, and every device extension. |
| `va_reserve` | Whether the guest address-space layout of [hle_svc.c](../../host/hle_svc.c) (`reserve_guest_as`: one `PROT_NONE`, `MAP_PRIVATE \| MAP_ANON` block; 64 GiB alias + 2 GiB stack + heap on the Mac, 16 GiB alias on large-VA iPhones) fits: largest reservation, 39- or 48-bit VA, `MAP_FIXED` / `MAP_FIXED_NOREPLACE` inside a block, 4 KiB `mprotect` slices, a memfd mapped RW and RX, RWX and RW→RX for the nn::jit path, overcommit limits. |
| `tls_slot` | Which per-thread slot scheme the rewriter's stubs can use on Android, where `tpidrro_el0` is not the thread pointer: `exe_ie`, `so_ie` and `so_gd` (`__thread` in the executable / a dlopen'ed library), `bionic_slot` (a word of bionic's TCB) and `pthread_key`. Each must give "slot = `tpidr_el0` + one constant" on the main thread and 8 others. Also whether x18 and `tpidr_el0` survive a syscall and a signal, and whether bionic keeps a shadow call stack in x18. |

## Build

```sh
make -C dm/android/probes                 # Android arm64-v8a, API 29, into dm/android/probes/build/android
make -C dm/android/probes host-check      # va_reserve and tls_slot on glibc arm64 under qemu (smoke test only)
```

The NDK comes from `$ANDROID_NDK_HOME` (default `/opt/ndk/android-ndk-r27c`). `build/` is ignored by git. The glibc smoke test proves that the code runs; its numbers say nothing about the phone.

## Run on the phone

```sh
adb shell mkdir -p /data/local/tmp/dmprobe
adb push dm/android/probes/build/android/. /data/local/tmp/dmprobe/
adb shell 'cd /data/local/tmp/dmprobe && chmod 755 vk_pool vk_features va_reserve tls_slot'
adb shell 'cd /data/local/tmp/dmprobe && for p in vk_features vk_pool va_reserve tls_slot; do ./$p > $p.txt 2>&1; echo "$p exit $?"; done'
adb pull /data/local/tmp/dmprobe/ probe-results/
```

Extra runs:

- `./tls_slot --app-slot=N` writes `tpidr_el0[N]` and checks that it survives libc calls, a syscall and a signal on every thread. The NDK headers do not define bionic's slot numbers (see below), so take N from bionic's `tls_defines.h` for the phone's Android release, and compare it with the `tcb_word[...]` lines of a plain run (a usable slot reads 0 on every thread).
- `./vk_pool --mprotect` also makes an imported page read-only and lets the GPU write it, which the host's dirty tracking would do. It can fault the GPU, so it is not in the default run.
- `./vk_features 1` or `./vk_pool --device=1` picks another Vulkan device if there is more than one.

adb runs these programs in the `shell` SELinux domain, not in an app's domain. The memory results that SELinux decides (RWX mappings, executable memfd mappings) can differ inside an app; repeat `va_reserve` from an app before relying on them.

## Turnip

The probes link the system `libvulkan.so`, which loads the vendor driver only, so a plain run tests Qualcomm's driver. `driver_name`, `driver_info` and `driver_id` (from `VkPhysicalDeviceDriverProperties`) tell which driver answered. How to run the same probes on Turnip is still to be worked out. The routes to try are: loading Turnip in an app process with libadrenotools, as Android Switch emulators do; or a probe build that does not use the loader and gets its entry points from the Turnip library's `vk_icdGetInstanceProcAddr`. Neither is done here.

## Facts found while writing the probes

- NDK r27c's sysroot has no bionic TLS slot numbers (no `TLS_SLOT_*` anywhere under `toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/include`). They are in bionic's platform source, not in the NDK, so a slot number is not part of the NDK's API.
- `sysroot/usr/include/sys/thread_properties.h` declares `__libc_get_static_tls_bounds` from API 31. `tls_slot` looks it up with `dlsym` and prints the static TLS range relative to `tpidr_el0`.
- With `aarch64-linux-android29-clang`, `__thread` is native ELF TLS (no emulated TLS): the executable's TLS segment is 64-byte aligned, the initial-exec library has `R_AARCH64_TLS_TPREL64` and the `STATIC_TLS` flag, and the default-model library uses `R_AARCH64_TLSDESC`.
- The NDK's clang does not allocate x18 for the Android target: a function with high register pressure uses x18 when built for `aarch64-linux-gnu`, and never when built for `aarch64-linux-android29`. On glibc x18 is an ordinary scratch register, so `tls_slot`'s x18 results under qemu do not apply to Android.

## Results

Fill in one column for each driver tested.

| Question | Line(s) to read | Qualcomm driver | Turnip |
|---|---|---|---|
| Driver | `driver_name`, `driver_info`, `api_version` | | |
| Host-pointer import | `pool_host_pointer`, `host.minImportedHostPointerAlignment` | | |
| memfd and its alias | `host_memfd_shared`, `host_memfd_both_aliases_imported` | | |
| Sub-range import | `host_subrange_*` | | |
| GPU write to a read-only page (`--mprotect`) | `host_mprotect_gpu_write` | | |
| AHardwareBuffer import | `pool_ahb`, `ahb_locked_during_gpu` | | |
| Largest BLOB | `ahb_largest_mib` | | |
| AHB fd at a chosen address | `ahb_fd_remap` | | |
| Transform feedback, geometry, tessellation | `ext.VK_EXT_transform_feedback`, `feature.geometryShader`, `feature.tessellationShader` | | |
| BC formats | `feature.textureCompressionBC`, `format.BC*` | | |
| D24S8 | `format.D24_UNORM_S8_UINT` | | |
| Dynamic state | `ext.VK_EXT_extended_dynamic_state*`, `eds3.*` | | |

| Question | Line(s) to read | Result |
|---|---|---|
| Page size | `page_size` | |
| VA bits | `va_bits_inferred`, `maps_highest_end` | |
| Largest reservation | `largest_noreserve`, `largest_hostflags` | |
| 64 / 128 GiB with the host's flags | `reserve_hostflags_64G`, `reserve_hostflags_128G` | |
| 4 KiB mprotect | `mprotect_4k_slices` | |
| memfd RW + RX alias | `memfd_double_map` | |
| RWX, RW→RX | `rwx_anon`, `rw_rx_flip` | |
| Overcommit | `overcommit_memory`, `mprotect_2G_none_to_rw`, `rw_private_64G_reserve` | |
| `exe_ie` | verdict line | |
| `so_ie` (dlopen'ed library, initial-exec) | `dlopen_ie_lib`, verdict line | |
| `so_gd` | verdict line | |
| `bionic_slot` (with `--app-slot=N`) | verdict line, `tcb_word[...]` | |
| `pthread_key` | verdict line | |
| x18 / `tpidr_el0` across syscall and signal | `x18_syscall`, `x18_signal`, `tp_syscall`, `tp_signal` | |
| Shadow call stack in x18 | `bionic_x18`, `thread_t*` | |
