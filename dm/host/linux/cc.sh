#!/usr/bin/env bash
# Linux / Android compat (dm/host/linux): the compiler line of the Linux builds. tests/Makefile.linux runs the unit tests' own rules (tests/Makefile) with
# CLANG set to this script, so every test is built exactly as on the Mac, with these changes:
#   - the target: aarch64 Linux (glibc) by default; DM_LINUX_CC overrides the compiler (e.g. the NDK's aarch64-linux-android29-clang, which needs no --target)
#   - the compat layer: -I linux/include (TargetConditionals.h and the Mach / CommonCrypto / dispatch / AudioToolbox subsets) and -include linux/dm_linux_compat.h, and
#     linux/compat.c, linux/dispatch.c and linux/audiotoolbox.c (the AudioUnit: a silent clock, AAudio on Android) on links; with clang, -fblocks and linux/blocks.c (the blocks runtime glibc and bionic lack), so dispatch_async(q, ^{ ... }) builds as on Apple
#   - Apple-only flags dropped: -framework X, -fobjc-arc, -Wl,-dead_strip, -mmacosx-version-min=
#   - sanitizers: there is no aarch64 compiler-rt here, so UBSan becomes trap mode (-fsanitize-trap: the check stays, a failure is SIGILL) and ASan / TSan are dropped
#     (DM_LINUX_KEEP_SAN=1 keeps them, for a toolchain that has the runtimes)
#   - -Wno-format: the host prints uint64_t with %llx / %llu, right on every LP64 target (64 bits either way), but uint64_t is unsigned long on Linux and unsigned long long
#     on Apple, so clang's -Wformat flags every such line here; the Apple builds keep checking formats
#   - -Wno-unknown-attributes: save_sync.c marks its magic strings __attribute__((nonstring)), which Apple clang and GCC know and clang 18 does not
#   - x18 stays reserved (-ffixed-x18), as Apple's and Android's ABIs reserve it: guest code keeps the Switch's x18 there across calls into the host
set -e
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cc=(${DM_LINUX_CC:-clang --target=aarch64-linux-gnu})
out=() link=1 skip=0 san_ub=0 objc=0
for a in "$@"; do
    if [ $skip = 1 ]; then skip=0; continue; fi
    case "$a" in
        -framework) skip=1 ;;
        -fobjc-arc|-Wl,-dead_strip|-mmacosx-version-min=*) ;;
        -c|-E|-S|-fsyntax-only|-M|-MM) link=0; out+=("$a") ;;
        -fsanitize=*)
            if [ -n "$DM_LINUX_KEEP_SAN" ]; then out+=("$a"); else
                case "$a" in *undefined*) san_ub=1 ;; esac
            fi ;;
        *.m) objc=1; out+=("$a") ;;
        *) out+=("$a") ;;
    esac
done
if [ $objc = 1 ]; then echo "cc.sh: Objective-C source on a Linux build: $*" >&2; exit 1; fi
[ $san_ub = 1 ] && out+=(-fsanitize=undefined -fsanitize-trap=undefined)
extra=(-ffixed-x18 -I"$here/include" -include "$here/dm_linux_compat.h")
case "$(basename "${cc[0]}")" in *gcc*|*g++*) ;; *) extra+=(-fblocks) ;; esac   # GCC has no blocks: the dispatch shim's block forms are then left out
lib=()
if [ $link = 1 ]; then
    lib=("$here/compat.c" "$here/dispatch.c" "$here/blocks.c" "$here/audiotoolbox.c" -lm -ldl)
    case "$(basename "${cc[0]}")" in *android*) lib+=(-laaudio) ;; *) lib+=(-lpthread) ;; esac   # bionic has pthreads in libc and no libpthread; audiotoolbox.c's AudioUnit is AAudio there
fi
exec "${cc[@]}" "${extra[@]}" "${out[@]}" -Wno-format -Wno-unknown-attributes "${lib[@]}"
