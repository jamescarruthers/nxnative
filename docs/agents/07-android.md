# 07 — Linux and Android: building and testing the port

The Android port runs the same host, rewriter and graphics record layer on a Linux kernel, with Vulkan in place of Metal. What exists so far was written and tested on an x86_64 Linux machine: the rewriter's `linux` target, the host's compatibility layer and its unit tests under `qemu-user`, a host that links for Linux arm64 and for Android, the shader chain's SPIR-V output, a first Vulkan replay checked on Mesa's software driver, and device probes. None of it has run on a phone, no game has been loaded on it, and none of these changes has been built on a Mac. This page says how to build and check each part here, the rule an edit to a shared host file must keep, and what is open. The mechanisms and their failures are entries in the [subsystem references](../reference/README.md), found through the [symptom index](symptoms.md) (search it for `linux` or `Linux`).

## 1. Toolchains

Everything below runs on Ubuntu 24.04, x86_64. An arm64 Linux machine runs the arm64 binaries directly: the makefiles leave `RUN` empty there.

| Need | Package or tool | Used by |
|---|---|---|
| C compiler for aarch64 Linux | `clang` (18 here) with `--target=aarch64-linux-gnu`, the default of `dm/host/linux/cc.sh` (`DM_LINUX_CC` overrides it) | the host, its tests, the Vulkan replay's arm64 build |
| arm64 sysroot, start files, binutils | `gcc-aarch64-linux-gnu` (brings `libc6-dev-arm64-cross` into `/usr/aarch64-linux-gnu`) | clang's link for that target; the probes' glibc build (`aarch64-linux-gnu-gcc`) |
| zlib for arm64 | not packaged for the cross sysroot: build zlib with `aarch64-linux-gnu-gcc` and install it with `--prefix=/usr/aarch64-linux-gnu`, as the [CI job](#6-continuous-integration) does | the host link (`-lz`, the album's PNG writer) and `t_mii_sysdata` |
| `llvm-ar` (optional) | `llvm` | `dm/host/Makefile.linux`'s libvpx, dav1d and opus archives; without it the makefile uses `aarch64-linux-gnu-ar` |
| arm64 emulation | `qemu-user-static` (`qemu-aarch64-static -L /usr/aarch64-linux-gnu`) | the unit tests, `dmhost --check-tables`, the probes' `host-check` |
| Android NDK | r27c at `/opt/ndk/android-ndk-r27c` (`NDK=` for the host makefile, `ANDROID_NDK_HOME` for the probes) | `TARGET=android`, the probes |
| Vulkan on the build machine | `libvulkan-dev` (the loader), `mesa-vulkan-drivers` (lavapipe) | `dm/gfx/tests/Makefile.linux check`; the replay opens `libvulkan.so.1` itself |
| Vulkan for arm64 under qemu | an arm64 root with Ubuntu's arm64 `mesa-vulkan-drivers` and `libvulkan1`, made by `dm/gfx/tests/linux/arm64_vk_sysroot.sh <folder>` (a private apt state: the machine's packages and architectures are not touched) | `dm/gfx/tests/Makefile.linux check-qemu` |
| Shader tools | `glslang-tools` (`glslangValidator`), `spirv-tools` (`spirv-val`) | the replay test's fixtures, `test_dmsh_spv.py` |
| Python | `python3` with `capstone>=5,<6` and `lz4` (`pytest` to run the test files as below) | the rewriter, `linux_image.py`, the tool tests |

The Vulkan headers are the repository's (`dm/third_party/vulkan-headers`). The shader translator for this machine (`XLATE`, a build of `dm/gfx/tools/dmsh_xlate`) needs .NET 10 and is only needed for the translator half of `test_dmsh_spv.py`, which skips without it; how to build it is in [shaders](../reference/shaders.md#vulkan-output-of-the-translation-chain).

## 2. The host's unit tests

```sh
make -C dm/host/tests -f Makefile.linux GAME=010015100B514000 run
make -C dm/host/tests -f Makefile.linux GAME=010015100B514000 one T1=t_linux_vm   # one test
```

`run` builds every test of `LINUX_TESTS` into `dm/host/tests/build/linux/` with the Mac makefile's own rules (`CLANG` set to `linux/cc.sh`), runs each under `qemu-aarch64`, prints `PASS`, `FAIL` or `NOT BUILT` per test and a `SKIPPED` line per test left out with its reason, then `linux tests: N passed, N failed, N not built, N skipped`; it fails when a test failed or did not build. A test's output is in `build/linux/<test>.run.log`, a build failure in `<test>.build.log`. Five tests that re-execute their own arm64 binary, or whose child's output qemu overwrites, are skipped under qemu and run on an arm64 machine (`QEMU_ONLY_SKIPPED`). `cc.sh` drops ASan and TSan (no aarch64 runtimes here; `DM_LINUX_KEEP_SAN=1` keeps them) and turns UBSan into trap mode. The Linux-only tests: `t_linux_compat` (the compatibility layer), `t_linux_vm` (memfd aliasing), `t_loader_linux` (a synthetic image rewritten with `DM_TARGET=linux`, made by `linux_image.py`, loaded and run), `t_net_resolve_linux`, `t_ssl_linux`, `t_tls_mbedtls` (the TLS engine against mbedTLS's own server on loopback, with certificates made at run time; it builds its own copy of `dm/third_party/mbedtls` with the server parts), `t_lan_discovery_linux`, `t_aac_linux` (the AudioConverter on the FDK AAC decoder, and `hle_movie.c`'s calls to it, on synthetic fixtures in `dm/host/tests/aac`). Any profile does for `GAME`: the tests are about code.

The tool tests that concern the port run on any machine:

```sh
python3 -m pytest -q dm/tools/tests/test_rewrite_target.py dm/tools/tests/test_dmsh_spv.py
```

## 3. The host

```sh
make -C dm/host -f Makefile.linux GAME=010015100B514000                  # Linux arm64 (glibc)
make -C dm/host -f Makefile.linux GAME=010015100B514000 TARGET=android   # Android, API 29, with the NDK (what the APK packs)
make -C dm/host -f Makefile.linux GAME=010015100B514000 GFX=null         # either target with the null replay
```

Outputs are under `dm/host/gen/<TARGET>/` (`<GAME>/dmhost`, its objects, and the third-party libraries). The Linux link ends with `dmhost --check-tables` under qemu, as the Mac build runs it, and deletes the binary if it fails; the Android binary is linked but not run (a device runs `dmhost --check-tables`). `GFX` picks what the NVN record layer hands its work to: `vk` (the default on both targets) is the Vulkan replay of `dm/gfx/vkr` ([4](#4-the-vulkan-replay)), which opens `libvulkan.so.1` at run time (the link needs no Vulkan library; with no device it logs `[RED]` and only signals events and syncs); `null` is `linux/gfx_null_linux.c`, which runs each submission's buffer copies, fills and reports on the CPU, draws nothing and logs `[RED]` once for draws, compute, texture copies and texel reads. On Android the front end is the app's (`dm/android/app/native/host`, [its README](../../dm/android/app/README.md)) and presents through `vkr_front.h`; on Linux it has no window (`linux/front_linux.c`), so the replay presents offscreen (`DM_NVN_SHOT`, DM_CTL `shot`). TLS is `linux/tls_mbedtls.c` on the vendored mbedTLS ([TLS on Linux](../reference/services.md#tls-and-lan-discovery-on-linux-without-their-system-services)). Audio goes to a silent sink (AAudio on Android), and H.264 is `[RED]` on desktop Linux (AMediaCodec on Android). AAC movie sound is decoded on both targets by `linux/aac_linux.c` on the vendored FDK decoder ([AAC on Linux and Android](../reference/movies.md#aac-on-linux-and-android-audioconverter-on-the-fdk-decoder)), C++ built without a C++ runtime. The NDK's tools come from the build machine's prebuilt folder (`NDK_HOST`, `darwin-x86_64` on a Mac: untested) and its own `llvm-ar`. The top of `dm/host/Makefile.linux` lists each Apple-only file and what stands in for it. The Mac `Makefile` is unchanged and remains the reference.

Third-party code the Android host links needs a row in the APK's licence notices (`dm/android/app/notices/notices.tsv`); the APK build stops when a `dm/third_party` folder `Makefile.linux` names has none ([Licence notices](../../dm/android/app/README.md#licence-notices)).

## 4. The Vulkan replay

```sh
make -C dm/gfx/tests -f Makefile.linux GAME=010015100B514000 check
```

It builds `hle_nvn.c` with the replay of `dm/gfx/vkr` in place of `nvn_mtl.m` for x86_64 (x86 copies of `hle.h`'s two arm64 pieces and of the NVN slot trampolines are generated), compiles the test's GLSL fixtures with `glslangValidator` and passes them through the chain's Vulkan output step (`dmsh_spv.py`), then runs `t_vk_nvn` once per pool backing (`DM_VK_POOL=import`, then `copy`) on whatever Vulkan driver the machine has (lavapipe here; `DM_VK_DEVICE=<n>` picks another), and `vkr_coverage.py --check`, which keeps the opcode table of `dm/gfx/vkr/VULKAN.md` current. Each run ends with `N of N checks passed (pool backing …)`. The import run saves its first frame (`DM_NVN_SHOT`), which must exist. The test also covers what the host links from the replay beyond its interface headers: the present progress `hle_vi.c` reads, DM_CTL `shot`, the picture's shape reported to the front end, and the prebuild tool's answer. For an arm64 binary, the head of `dm/gfx/tests/Makefile.linux` gives the `ARCH=aarch64 … all-bin` lines for glibc and for the NDK; their replay objects are compiled with the host's flags (x18 reserved, the compat header). The glibc one runs here under qemu-user on Ubuntu's arm64 lavapipe, with the same checks:

```sh
dm/gfx/tests/linux/arm64_vk_sysroot.sh <folder>    # once: an arm64 root with Mesa's Vulkan drivers and the loader
make -C dm/gfx/tests -f Makefile.linux GAME=010015100B514000 ARCH=aarch64 CC="clang --target=aarch64-linux-gnu" VK_SYSROOT=<folder> check-qemu
```

That is as near as this machine gets to the host's own path: `dmhost` itself needs a game to reach the replay. What the replay implements, and what still reports `[RED]`, is in `dm/gfx/vkr/VULKAN.md`.

### Guest Vulkan (the pass-through)

A game that renders with Vulkan on the console (the graphics API column of the games table) gets `dm/gfx/vkp` on Linux and Android: its `vk*` imports resolve to a pass-through layer on the replay's device (`dmhost` links it with `GFX=vk` for every profile). `check` above ends with its test; alone:

```sh
make -C dm/gfx/tests -f Makefile.linux GAME=010015100B514000 check-vkp
python3 dm/gfx/vkp/vkp_coverage.py --check    # every entry point hle_vk.m hooks, and its state here
```

`t_vk_pass` runs once per memory backing (`DM_VK_POOL=import`, `copy`), then under the Khronos validation layer when it is installed (a message fails it). The design, what is not done and what is unverified are in [`dm/gfx/vkp/VKPASS.md`](../../dm/gfx/vkp/VKPASS.md).

## 5. Keeping the Apple builds unchanged

Linux support lives in `dm/host/linux` (force-included by `cc.sh`, never on an Apple include path) and in branches of shared files. The rule for a shared file that the Apple builds compile (host, graphics, test sources): every edit is under a Linux or non-Apple conditional (`#ifdef __linux__`, `#ifndef __APPLE__`, or the `#else` of an `#ifdef __APPLE__`), so the file's Apple preprocessed output is the same as before. No Mac is needed to show that:

```sh
GAME=010015100B514000 dm/host/linux/apple_check.sh hle_svc.c loader.c ../gfx/nvn/hle_nvn.c
```

Paths are relative to `dm/host`. It preprocesses each file for `arm64-apple-macos14` and `arm64-apple-ios17` (with `__APPLE__` and the `TARGET_OS_*` values, every system header replaced by an empty stub) from git `HEAD` and from the working tree, compares the token streams, and prints `SAME` or `DIFF` (with the first lines of the difference) per file and target; it exits 1 on any `DIFF` or a file it cannot check. It needs `dm/host/gen/<GAME>/game_profile.h` (`make -C dm/host game_profile GAME=<id>`; the Linux builds make it). Run it on every shared file a change edits, and say in the commit which files were checked. A `DIFF` is either an edit outside a conditional (move it) or a real Apple change, which then needs a Mac build and the Mac checks of [06](06-dev-loop.md). Line-number-only differences (`__LINE__`) in a test source are worth naming, not hiding. `TargetConditionals.h` on Linux defines every Apple target as 0, so an `#if TARGET_OS_IPHONE` takes the Mac branch there: a source that needs its own Linux branch tests `__linux__`.

## 6. Continuous integration

`.github/workflows/linux-port.yml` runs on `ubuntu-24.04` for pull requests and pushes to `main` that touch the host, the graphics code, the tools, the probes or the docs: the host's unit tests under qemu, the Linux host link with `--check-tables`, the Vulkan replay check on lavapipe, and `test_rewrite_target.py`, `test_dmsh_spv.py`, `test_docs.py` and `test_env_switches.py`. It builds no translator, so `test_dmsh_spv.py`'s translator test is skipped there, and it builds neither the Android host nor the probes (no NDK on the runner). The Linux host it links has the Vulkan replay (`GFX=vk`, the default), which needs nothing more at link time; `check-qemu` is not run there.

## 7. The probes

Four programs in `dm/android/probes` answer the questions the port needs a phone for: whether guest memory can be a GPU buffer in place (`vk_pool`), what the Vulkan driver offers (`vk_features`), the address space and mapping rules (`va_reserve`), and which thread slot scheme works on bionic (`tls_slot`).

```sh
make -C dm/android/probes              # NDK build into dm/android/probes/build/android
make -C dm/android/probes host-check   # va_reserve and tls_slot for glibc arm64, run under qemu
```

`host-check` only shows that the code runs: its numbers are the build machine's. The adb commands, what each verdict line decides and the result tables to fill in are in the [probes' README](../../dm/android/probes/README.md). Run them on the phone before relying on any open item below, and write the results into that README.

## 8. What is open

- **Nothing has run on Android.** Neither `dmhost` (with the app's front end and the Vulkan replay) nor the probes; the AAudio sink, the AMediaCodec decoder and the replay's swapchain on the app's window need a device. No game module has been loaded on Linux.
- **x18 on Linux glibc.** The host keeps x18 for the guest (`-ffixed-x18`) and Android's libraries do not use it, but glibc's and Mesa's arm64 code may; nothing restores it when a guest thread's call into the host reaches them (the Vulkan driver, through the replay, is one such path). Only an arm64 Linux run of a game would show whether this matters.
- **No Mac or iOS build** of these changes; `apple_check.sh` is the only evidence that the Apple builds are unchanged.
- **Thread slots in a library.** An Android app loads native code with `dlopen`; whether bionic accepts the host's initial-exec slot array there is `tls_slot`'s `so_ie` verdict ([thread slots in static TLS](../reference/rewriter.md#thread-slots-in-static-tls-on-linux-and-android)).
- **Memory pools on the phone's GPU.** `vk_pool` decides between the import and copy backings, or a third one on `AHardwareBuffer`.
- **Signals.** Handlers that the C library or the app's runtime install are not known to use the alternate stack the rewriter's stubs need ([signal frames below sp](../reference/rewriter.md#signal-frames-over-the-stubs-words-below-sp-on-linux)).
- **Real-time threads.** An app may not use the deadline policy; what its audio and submit threads get instead is not measured ([time-constraint threads](../reference/threads.md#time-constraint-threads-as-sched_deadline-on-linux)).
- **Services without a system counterpart:** LAN discovery has no front end ([TLS and LAN discovery on Linux](../reference/services.md#tls-and-lan-discovery-on-linux-without-their-system-services)); there is no window.
- **AAC** decodes on the FDK decoder under qemu, from synthetic streams only: no game's AAC has been decoded with it and none heard on a phone. It does no sample rate conversion (an HE-AAC stream whose destination was given its core rate plays at the decoded rate, with a `[RED]` line), and the console's 5.1 channel order is assumed to be AudioToolbox's ([AAC on Linux and Android](../reference/movies.md#aac-on-linux-and-android-audioconverter-on-the-fdk-decoder)).
- **TLS on real servers.** The mbedTLS engine has only met mbedTLS's own server on loopback: no game's servers, no public server, and not Android's root store (its folder layout is read by the same code as the test's bundle, but no device has run it). TLS 1.0 and 1.1 are not available (mbedTLS 3), where the Apple build could still negotiate them; one root of Ubuntu's bundle (a P-521 key) is not parsed.
- **The Vulkan replay** covers part of the record stream and has run only on lavapipe (x86_64, and arm64 under qemu-user); its presentation has run only on a headless surface; the shader chain's Vulkan output has not translated real game shaders ([shaders](../reference/shaders.md#vulkan-output-of-the-translation-chain)).
- **The NSP script's Android output** (`--platform android`, [docs/development.md](../development.md#android-output)) has packed only synthetic modules and shaders: no game's, no phone has installed its APK or read its game folder, and `adb push` into `Android/data` (which newer Android versions restrict for apps other than the owner) is unverified. It packs NVN and Vulkan games. A Vulkan game gets no shader stage and no `shaders/` folder: the host's pass-through ([Guest Vulkan](#guest-vulkan-the-pass-through)) hands the game's SPIR-V to the driver, so `vk_shaders.py`'s Metal library and the Mac capture of SPIR-V a game generates at run time (Super Mario Galaxy) are skipped with a line each, and neither the translator nor `spirv-val` is needed for it (when they are all that is missing, the script goes on and stops an NVN game before its rewrite). No Vulkan game has been packed from its own files or run on the pass-through: what it lacks (BC textures on Adreno, push descriptors, sparse binding, console features the shared device does not enable, shots; [VKPASS.md](../../dm/gfx/vkp/VKPASS.md#what-a-vulkan-game-would-meet-first)) logs `[RED] [vkp]` at run time, and the build ends with a `[RED]` line saying so. It refuses OpenGL games (the GL layer is Metal's), a game of several programs (3D All-Stars among the Vulkan ones), and every step that boots the game in the Mac host (an NVN game's run-time shader captures and decoders, NROs only the game decodes), which would need a host that runs Linux-rewritten modules on the build machine. It skips, with a line each: the heap and address region checks of a provisional or derived profile (the same reason), the `nn::jit` capture, the pipeline archive and the prewarm lists' pipelines (Metal's; the replay keeps its own Vulkan pipeline cache), the icon and the frame-rate counter (the app has neither), and the Apple settings. The shared fonts are cut from macOS's fonts, so a build on Linux has none unless an earlier Mac build of the game left them. An NSP input works only on a Mac (the committed `nx_extract` is a macOS executable); on Linux the script takes a dump folder, a NUP or a build folder. The replay reads the library folder, not the packed `.img` the Apple builds read.
- **Branch protection** is not enabled in any build, so the stubs' BTI landing pads are unexercised ([BTI landing pads](../reference/threads.md#bti-landing-pads-on-the-hosts-gate-stubs)).

## 9. The unit tests as a non-root user

The CI job runs `make -C dm/host/tests -f Makefile.linux GAME=<id> run` as the runner's own user, in a checkout that user owns; it passes there as it does as root. Under qemu-user as a non-root user, two kernel facilities the Linux layer can use are missing, so these paths are exercised only as root here, or on an arm64 Linux machine:

- `mach_vm_remap` of a shared mapping no owner registered. qemu-user does not emulate `mremap` with an old size of 0, and `/proc/self/map_files` needs `CAP_SYS_ADMIN` (`CAP_CHECKPOINT_RESTORE`). `t_linux_compat` prints `not runnable here: …` for those checks and runs the rest; the host's own memory is registered and needs neither ([memory](../reference/memory.md#linux-aliases-only-memory-that-comes-from-a-file)).
- `IP_BOUND_IF`'s `SO_BINDTODEVICE` fallback. qemu-user 8.2 does not translate `IP_UNICAST_IF`, so `t_net` takes the fallback there; rebinding an accepted connection needs `CAP_NET_RAW`, and the host leaves a connection already bound to the interface as it is ([network mode on Linux](../reference/services.md#network-mode-on-linux-darwins-socket-calls-and-constants)). A phone's kernel takes `IP_UNICAST_IF`.

The memory tests raise their open file limit to 4096, as `dmhost` does, since a 64 MB-chunk guest is about 2,000 descriptors on Linux.
