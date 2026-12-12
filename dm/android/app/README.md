# The Android app

The app shell of the Android port: an activity that owns a `SurfaceView` and hands its window to the host, the activity's lifecycle, controllers and touch, the game folder, and the native glue between them. It builds here into a debug-signed APK (`scripts/build_apk.sh`); **no phone has run it yet**. The host it packs is the Android host of [`dm/host/Makefile.linux`](../../host/Makefile.linux) (`TARGET=android`), which links this app's front end and the Vulkan replay ([`dm/gfx/vkr`](../../gfx/vkr/VULKAN.md)); built with `GFX=null` (`scripts/build_apk.sh --gfx null`) it has the null replay instead, and the game runs with sound, input and lifecycle but shows no picture.

Target: arm64 phones with Android 13 or later (built for API 29 and up, as the host), Vulkan 1.3, 4 KB pages; the first is a Snapdragon 8 Gen 2.

## Process model

**The constraint.** Rewritten guest code reaches the host's four thread slots (`dm_slot` in [`dm.h`](../../host/dm.h)) as `tpidr_el0` + one constant: an initial-exec `__thread` array whose offset the loader writes into each module's key page. That holds only for static TLS, which on Android means a `__thread` in the executable or in a library loaded with it at startup. Bionic refuses an initial-exec TLS library that is `dlopen`ed, and an app's code is always `dlopen`ed: `System.loadLibrary` loads it into a process the zygote forked. So the host, as it is, cannot be an ordinary JNI library.

**The two transports.** The app is written so that either answer works; the activity and its records ([`dmfront_proto.h`](native/common/dmfront_proto.h)) are the same in both, and the choice is a build switch (`scripts/build_apk.sh --transport`, the native Makefile's `TRANSPORT`, Gradle's `dmTransport`).

| | `process` (default) | `inproc` |
|---|---|---|
| The host | the `dmhost` executable, packed as `lib/arm64-v8a/libdmhost.so` (the package installer extracts it into the app's native library folder, the one place an app targeting API 29+ may run a program from), started by `fork` + `execve` | `libdmhost.so`, a shared library `dlopen`ed by the JNI library, its `main` (built as `dm_main`, as the iOS app builds it) run on a thread with a 64 MiB stack |
| Thread slots | unchanged (static TLS of the executable: `exe_ie`) | need another scheme: a bionic TCB word, or the rewriter's stubs loading through a pointer; the loader and the rewriter change ([Host changes](#host-changes)) |
| Records | two `SOCK_SEQPACKET` socket pairs, at the child's fd 3 (control) and fd 4 (frames) | direct calls to `dmf_host_post`; the host's questions come back through a socket pair to the app's event thread |
| Window | the host has none: Android gives a `SurfaceView`'s window only to the app's process. The host makes an `AImageReader` and gives the replay its `ANativeWindow`, so the replay presents with an ordinary swapchain; each picture's `AHardwareBuffer` and fence go to the app, which shows it on a child `ASurfaceControl` of its window and gives it back with the compositor's release fence. Zero copy | the `SurfaceView`'s `ANativeWindow` itself, straight to `vkr_front_surface_android` |
| Cost | one more buffer hand-off per frame (at most one frame of latency in the app's mailbox); pacing is the compositor's, through the buffer returns | none |
| Failure | a host crash ends the child only: the app shows the status and the log | a host crash or exit ends the app |
| Lifecycle risk | Android 12+ kills "phantom" child processes that use much CPU in the background; the host freezes the guest clock and closes graphics when the activity stops, which should keep it below that, unverified. The child gets `SIGTERM` when the app's process dies (`PR_SET_PDEATHSIG`), the host's graceful exit | none beyond the app's own |

**Default: `process`**, because it works with the slot scheme as it is and keeps the host's crashes out of the app. It needs nothing from the phone that the probes have not asked: `exe_ie` (the scheme the host uses on Linux today) is the [`tls_slot`](../probes/README.md) probe's first verdict. If the phone shows `so_ie` working in a `dlopen`ed library (it should not), or the rewriter moves to a scheme that works there (`bionic_slot`, or a `pthread_key` at a fixed place), switching is `--transport inproc` plus the host built as a shared library.

What the probes decide, and how it changes this app:

- `tls_slot`: `exe_ie` must be "yes" for `process`; `so_ie`, `bionic_slot` or a reworked scheme for `inproc`.
- `va_reserve`, run from inside an app as its README asks: the guest address space and the JIT's mappings in the `untrusted_app` SELinux domain, which both transports share (the child is in the app's domain and user).
- `vk_pool` and `vk_features`: the replay's, not the app's.

Not yet asked by any probe, and needed for `process`: that a program run from the native library folder can use Vulkan, AAudio and `AMediaCodec` (Termux runs its programs this way; nothing has checked it for this host), and that the Vulkan driver accepts an `AImageReader` window for a swapchain. A probe for these is the next step on a phone (an `AImageReader` swapchain test is about 200 lines beside `vk_pool.c`).

## Layout

| Path | What |
|---|---|
| [`build.gradle`](build.gradle), [`settings.gradle`](settings.gradle) | one module, no libraries (no AndroidX, no Kotlin): Android Gradle Plugin 8.13, compile and target SDK 35, minimum 29, arm64-v8a only. The application ID is `nxnative.android.t<title ID>`, one app per game as on iOS (the host is built for one profile) |
| [`src/main/AndroidManifest.xml`](src/main/AndroidManifest.xml) | the launcher activity and the game activity (landscape, kept across configuration changes); Vulkan 1.3 required; network permissions for the host's network services |
| [`LauncherActivity.java`](src/main/java/nxnative/android/LauncherActivity.java) | the game folder's state, Play, "Import a game folder" (Storage Access Framework), the last log, "Open-source licences" |
| [`LicencesActivity.java`](src/main/java/nxnative/android/LicencesActivity.java) | the licence notices (`assets/THIRD_PARTY_NOTICES.txt`), selectable, in a scrolling view |
| [`notices/`](notices) | the licence notices: [`notices.tsv`](notices/notices.tsv), the generator [`make_notices.py`](notices/make_notices.py) and the NDK runtime's notices ([Licence notices](#licence-notices)) |
| [`GameActivity.java`](src/main/java/nxnative/android/GameActivity.java) | the `SurfaceView`, lifecycle, touches, controller events, the host's dialogs |
| [`PadInput.java`](src/main/java/nxnative/android/PadInput.java) | key codes and axes into the host's buttons and sticks |
| [`GameFiles.java`](src/main/java/nxnative/android/GameFiles.java) | the game folder, the host's arguments and environment |
| [`NativeHost.java`](src/main/java/nxnative/android/NativeHost.java) | the JNI surface |
| [`native/common/dmfront_proto.h`](native/common/dmfront_proto.h) | the records between app and host |
| [`native/app/dmapp_jni.c`](native/app/dmapp_jni.c), [`presenter.cpp`](native/app/presenter.cpp) | `libdmapp.so`: starting the host in either transport, the records, and (process) showing the host's pictures with `ASurfaceTransaction` |
| [`native/host/front_android.c`](native/host/front_android.c), [`frame_bridge_android.c`](native/host/frame_bridge_android.c) | linked into the host by `Makefile.linux` on `TARGET=android`: the front end ([`front.h`](../../host/front.h)) in place of `linux/front_linux.c`, and (process) the `AImageReader` window and the picture hand-off |
| [`native/Makefile`](native/Makefile) | both libraries, staged under `build/native/<title ID>-<transport>/jniLibs` for Gradle (the host is `Makefile.linux`'s `gen/android/<title ID>/dmhost`); `make check` builds both transports of the JNI library |

## Building

```
scripts/build_apk.sh --game 010015100B514000            # debug-signed: build/out/<title ID>.apk
scripts/build_apk.sh --game <id> --lint                 # and Android lint (no issues at present)
scripts/build_apk.sh --game <id> --release              # unsigned
scripts/build_apk.sh --game <id> --gfx null             # the host with the null replay (no picture; Makefile.linux GFX=null)
scripts/build_apk.sh --game <id> --transport inproc     # stops: needs the host as a shared library (HOST_LIB, Host changes)
```

It needs the NDK r27c (`ANDROID_NDK_HOME`), an Android SDK with `platforms;android-35` and build-tools (`ANDROID_HOME`), a JDK 17 or later and Gradle 8.13 up to 9.5 (`GRADLE` names another one than the `gradle` on `PATH`; 8.14.3 is the tested one) (no wrapper is checked in). The first build downloads the Android Gradle Plugin from Google's Maven repository and its libraries from Maven Central into `.gradle-home/` beside this file; the debug key is made in `.android-home/` (both git-ignored, kept out of the home folder). A build on another machine has another debug key: uninstall before installing its APK over one from elsewhere.

Both makefiles take the NDK's tools from the build machine's prebuilt folder (`linux-x86_64`, or `darwin-x86_64` on a Mac; `NDK_HOST` / `HOSTTAG` override it) and `Makefile.linux` takes the NDK's own `llvm-ar` for `TARGET=android`, so the APK should build on a Mac too; that has not been tried (no Mac here).

The APK's libraries are stripped; the host with its symbols, for a crash's addresses, stays at `dm/host/gen/android/<title ID>/dmhost`.

Installing: `adb install -r build/out/<title ID>.apk` (debug-signed, sideloading only; the repository never signs with a real key).

## Licence notices

The APK packs `assets/THIRD_PARTY_NOTICES.txt`, which the launcher's "Open-source licences" shows. It is written at build time by [`notices/make_notices.py`](notices/make_notices.py), which build.gradle's `dmNotices` task runs for every variant (so `scripts/build_apk.sh` and a plain `gradle assemble` both pack it; Gradle's `dmPython` property or `$PYTHON` names the Python, default `python3`). It lists each component of the native libraries with its version, licence, source path and upstream, then copies its licence files whole from the repository; no licence text is typed into the script or the table. What is in it, and why:

- nxnative's own `LICENSE` (MIT).
- What `dm/host/Makefile.linux` builds into the Android host from `dm/third_party`: libvpx (with its `PATENTS`), dav1d, Opus, the FDK AAC decoder, mbedTLS (Apache-2.0; upstream has no `NOTICE` file), stb_vorbis, and the Vulkan headers (their `LICENSE.md` and upstream's `LICENSES/` texts).
- Third-party code outside `dm/third_party` that the Android host compiles: `dm/gfx/nvn/include/nvn.h` (MIT, its own header comment), deko3d's texture layout algorithm in `dm/gfx/nvn/nvn_tex.c` (zlib, `dm/third_party/deko3d/LICENSE`, upstream's file) and MacNativeGames' parts of the same file (MIT). The other MacNativeGames code (`nvn_mtl.m`, `Program.cs`), SPIRV-Cross, Ryujinx, LZHAM and FLIP are Apple-only or build tools and are not in the APK.
- The NDK's runtime linked into the libraries: bionic's start-up objects (`crtbegin_*.o`, `crtend_*.o`: BSD-2-Clause and Apache-2.0, The Android Open Source Project) in both, and compiler-rt's builtins (`libclang_rt.builtins`: the outline atomics, `__clear_cache`, CPU feature detection, 128-bit division) in `libdmhost.so`, under Apache-2.0 with LLVM Exceptions, whose exception waives the notice conditions for compiled object code (its text is included for information). `notices/ndk_bionic_crt.txt` holds the entries of r27c's `sysroot/NOTICE` whose text is the licence header of `crtbegin.c`, `crtbegin_so.c`, `crtend.S`, `crtend_so.S`, `crtbrand.S`, `crt_pad_segment.S`, `__dso_handle.h`, `__dso_handle_so.h`, `atexit.h` and `pthread_atfork.h` (bionic tag `ndk-r27c`); `notices/ndk_llvm.txt` is the first section of the toolchain's `NOTICE`. With `ANDROID_NDK_HOME` set (`build_apk.sh` sets it) the build checks that the NDK's files still hold both, and fails otherwise. No C++ library and no libunwind is linked (the C++ of `presenter.cpp` and the FDK decoder uses none); zlib, AAudio, the media NDK and the window libraries are the phone's own shared libraries.
- For the FDK decoder, whose licence asks that the source be offered to whoever receives a binary, the entry says where its complete source is: `dm/third_party/fdk-aac` of the source repository the app was built from, and upstream.

The notices state what the app contains and under which terms; whether a distribution meets those terms is for whoever distributes it.

Before writing, the script checks the table against the build and stops the build on a mismatch: every `dm/third_party` folder that `Makefile.linux` or `native/Makefile` names must be covered by a row, and every licence file and source path a row names must exist. `dm/tools/tests/test_apk_notices.py` runs it without the Android SDK (in CI too) and checks the FDK and Apache-2.0 texts are in the output whole.

**Adding a component:** a library the Android host or `libdmapp.so` links (or code taken from elsewhere into a file they compile) gets a row in `notices/notices.tsv`: the component, version, licence, its licence files (comma-separated, from the repository root; `path#header` takes a source file's first `/* */` comment), where its source is, its upstream, and the `dm/third_party` folders it covers. Put the licence file in the repository first, copied from upstream, never retyped; a dependency in `dm/third_party` keeps it in its own folder. For a new NDK, copy the same entries from its `NOTICE` files into the two `ndk_*.txt` files if the build reports they changed.

## Game files

The player's own, never in the APK. The game folder holds what the NSP script makes from the player's NSP for this host:

```
game/dm/                 the host's modules folder (its first argument)
game/romfs.img | romfs/  the RomFS (DM_ROMFS)
game/control.nacp        the game's control data, if any: the host reads it, html/ and romfs_programs/ beside the RomFS
game/aoc/                add-on content (DM_AOC_DIR), if any
game/shaders/            an NVN game's shader libraries (DM_MSL_DIR; the replay reads v-<DMSH_CHAIN>-<DMSH_VK_CHAIN>/ under it); a Vulkan game has none
game/font/               the shared-font stand-ins (DM_FONT_DIR)
game/env.txt             optional DM_* settings, KEY=VALUE per line
```

It is looked for in the app's internal storage (`files/game`, where "Import a game folder" copies a folder picked with the Storage Access Framework: the host opens files by path and maps them, which a document URI does not allow) and then in its external storage, `Android/data/<application ID>/files/game` (reached by `adb push` and by a computer's file transfer). Saves (`DM_SAVE`), temporary files, the SD card and system folders stay internal; the log (`log.txt`, the previous one `log.prev.txt`) and the album are external, so the player can fetch them. `scripts/build_ipa_from_nsp.py --platform android` writes this folder beside the APK ([docs/development.md](../../../docs/development.md#android-output)). The shader folder is the one the replay reads ([`vkr_shader.c`](../../gfx/vkr/vkr_shader.c) `vkr_shader_dir`); before this was written down, this page and `GameFiles.java` named it `vk/`, which the replay never read. A Vulkan game's folder has no `shaders/` (the app then sets no `DM_MSL_DIR`): the host's guest Vulkan pass-through ([`VKPASS.md`](../../gfx/vkp/VKPASS.md)) hands the game's own SPIR-V to the driver.

## Input, sound, lifecycle

- Controllers: each input device that is a gamepad or joystick is a player of its own, as on the Mac and the iPhone ([`pad_slots.h`](../../host/pad_slots.h)). Android names face buttons by an Xbox pad's positions; they go to the Switch button at the same place, and `DM_PAD_LETTERS` turns them into the letters' buttons except on Nintendo controllers (vendor 057e). Sticks get the host's dead zone ([`stick_deadzone.h`](../../host/stick_deadzone.h)); hats are the direction pad, analogue triggers ZL / ZR past half way. A controller's BACK key is minus; the system's back gesture asks whether to quit.
- Touch: the surface's pixels, mapped by the host onto the picture as the replay draws it (the largest rectangle of the picture's shape, centred), finger slots as [`front.h`](../../host/front.h) asks.
- Sound: the host's own AAudio sink (`dm/host/linux/audiotoolbox.c`), in whichever process the host runs.
- Lifecycle: `onPause` / `onStop` / `onStart` / `onResume` are the iPhone app's resign-active / background / foreground / active ([`front_ios.m`](../../ios/Sources/front_ios.m) `front_ios_focus_event`): focus, the guest clock frozen and graphics suspended in the background. `surfaceDestroyed` reaches `vkr_front_surface_lost` before the window goes; a new size is `vkr_front_resize` (inproc) or a new reader of that size (process).
- The host's questions: the software keyboard and the error applet are dialogs; the controller applet and the account picker answer as without a window, as `front_linux.c` does.

## Host changes

What this app needs from the owners of `dm/host`, `dm/gfx` and the NSP script. Items 1, 2, 4 and 5 are made; the rest are open.

1. **Made: the Android front end in `Makefile.linux`** (`dm/host`): on `TARGET=android` it links `native/host/front_android.c` and `frame_bridge_android.c` (include paths `native/common`, `native/host`, `dm/gfx/vkr`) in place of `linux/front_linux.c`, with `-landroid -lnativewindow`, and the app packs its `gen/android/<GAME>/dmhost`.
2. **Made: the Vulkan replay on Android** (`Makefile.linux` `GFX=vk`, the default; `dm/gfx/vkr` in place of `linux/gfx_null_linux.c`): the front end's calls reach [`vkr_front.h`](../../gfx/vkr/vkr_front.h)'s three functions (its weak stand-ins answer only in a `GFX=null` host). What the app expects of them, and where it stands (none of it has run on a phone):
   - `vkr_front_surface_lost` with no surface does nothing (the process transport calls it before every new reader): holds (it drops a surface only when there is one).
   - On an `AImageReader` window (process transport) the swapchain format is `VK_FORMAT_R8G8B8A8_UNORM` or `_SRGB`: the reader is `AIMAGE_FORMAT_RGBA_8888` and refuses other formats (HDR would need a reader of another format). Its present mode is FIFO; the pacing comes back through the reader's free images. The replay prefers the RGBA formats and asks for FIFO; whether the driver offers them on a reader's window is unverified.
   - The picture is drawn as the largest rectangle of its shape, centred, and the replay reports that shape to `front_picture_shape` when it changes, as `nvn_mtl.m` does: the front end maps touches with that rule.
   - `front_window_covered()` is 1 while there is no surface or the activity is stopped. The replay does not read it: frames finished while the window is gone go to the offscreen screen, as `vkr_front.h` says, which costs a copy each.
3. **The host as a shared library**, only for `inproc`: `main.c` built with `-Dmain=dm_main` (as `dm/ios` does), linked `-shared`, exporting `dm_main`, `dmf_host_post` and `dmf_host_set_sink`; and the thread-slot scheme the phone test picks (rewriter `DM_TARGET=linux` stubs, `loader.c`'s key page, `dm.h` `dm_slot`).
4. **Made, untested on a Mac: `Makefile.linux` on a Mac**: the NDK's prebuilt folder follows the build machine (`NDK_HOST`: `darwin-x86_64` on macOS), and `TARGET=android` takes the NDK's own `llvm-ar`. `TARGET=linux` still needs a cross toolchain for aarch64 Linux (`clang --target=aarch64-linux-gnu` with a sysroot) and `llvm-ar`, which a Mac does not have by default.
5. **Made, untested on a phone: the NSP script's Android output**: `--platform android` rewrites the modules for Linux, builds an NVN game's Vulkan shader library (a Vulkan game needs none: the pass-through takes its SPIR-V) and the APK, and writes the game folder above with the commands that copy it ([docs/development.md](../../../docs/development.md#android-output); what it skips or refuses: [07-android.md](../../../docs/agents/07-android.md#8-what-is-open)). It packs NVN and Vulkan games and refuses OpenGL games. Checked with synthetic modules and shaders, for an NVN and a Vulkan game's profile (`dm/tools/tests/test_nsp_android.py`, `test_nsp_android_shaders.py`), never with a game.
6. **Background sound**: the AudioUnit on AAudio keeps its stream open while the activity is stopped (the guest clock is frozen, so it plays nothing new); `front_ios.m` mutes in the background. A front-end hook to pause the stream would save power.

## Unverified

Everything that needs a phone: the transports themselves (fork and exec from the native library folder, the sockets, `AHardwareBuffer_sendHandleToUnixSocket` on a `SOCK_SEQPACKET` socket, a swapchain on an `AImageReader` window, `ASurfaceTransaction` presenting, the release fences), Vulkan, AAudio and `AMediaCodec` in a child process, the phantom process killer, controller mappings on real pads (Nintendo pads through the kernel's `hid-nintendo`: by position assumed), the display's size and refresh rate as the host reads them, and the SAF import of a many-GB folder (no progress bar beyond a count; it copies through internal storage). What was checked here: the APK builds and lint reports no issues; it packs the licence notices; both transports of the JNI library build with `-Werror`; the front end compiles with the host's own flags and the host links with it and the Vulkan replay; the replay itself passes its tests on Mesa's lavapipe, on x86_64 and on arm64 under qemu-user ([VULKAN.md](../../gfx/vkr/VULKAN.md)).

## Open

- A settings screen (the launcher's `DM_*` choices, as the iPhone app's), haptics, motion from the phone's sensors and controllers, the controller applet's prompt, the account picker, the progress screen.
- Saves leave the phone only through `adb` or the app's uninstall; no cloud saves.
- `Surface.setFrameRate` from `front_screen_match`, and the display's frame timeline for pacing.
