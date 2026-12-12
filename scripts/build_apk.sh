#!/usr/bin/env bash
# Build the Android app of one game (dm/android/app/README.md): the host for Android (dm/host/Makefile.linux TARGET=android: the app's front end and the Vulkan replay linked in),
# the app's JNI library, then the APK with Gradle.
# Usage: scripts/build_apk.sh --game <base game title ID> [--transport process|inproc] [--gfx vk|null] [--release] [--lint] [--out <folder>]
#   --gfx null: the host without a picture (Makefile.linux GFX=null, the null replay); default vk
#   (GAME=<title ID> in the environment works as --game, as for make -C dm/host and build_ipa.sh)
# The APK is debug-signed by default (the Android SDK's debug key, made on first use in the Android user folder below): installable by sideloading, never for a store. --release
# builds it unsigned (sign it yourself before installing). It holds no game files: the game folder goes on the phone separately (README.md, "Game files").
# It packs the licence notices of its native code as assets/THIRD_PARTY_NOTICES.txt (dm/android/app/notices/make_notices.py, run by Gradle; README.md, "Licence notices").
# Tools, each found as follows (the script stops and says what is missing):
#   NDK      ANDROID_NDK_HOME, else /opt/ndk/android-ndk-r27c (r27c is what the host is built with)
#   SDK      ANDROID_HOME (or ANDROID_SDK_ROOT), else /opt/android-sdk; needs platforms;android-35 and build-tools (sdkmanager "platforms;android-35" "build-tools;35.0.0")
#   JDK 17+  java on PATH (or JAVA_HOME)
#   Gradle   GRADLE, else gradle on PATH; 8.13 up to 9.5 (Android Gradle Plugin 8.13.2 needs 8.13 and uses a Gradle internal API that 9.6 removed; 8.14.3 is the tested one). The plugin comes from Google's Maven repository and its libraries from Maven Central
# Gradle's own cache and the Android user folder (the debug key) go under dm/android/app/.gradle-home and .android-home (git-ignored), not the home folder, unless
# GRADLE_USER_HOME / ANDROID_USER_HOME are set. Output: <out>/<title ID>.apk (default dm/android/app/build/out). Exit status non-zero on any failure.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo="$(cd "$here/.." && pwd)"
app="$repo/dm/android/app"
die() { echo "build_apk: $*" >&2; exit 1; }

game="${GAME:-}" transport=process gfx=vk variant=debug lint=0 out="$app/build/out"
while [ $# -gt 0 ]; do
    case "$1" in
        --game) game="${2:?--game needs a title ID}"; shift 2 ;;
        --transport) transport="${2:?--transport needs process or inproc}"; shift 2 ;;
        --gfx) gfx="${2:?--gfx needs vk or null}"; shift 2 ;;
        --release) variant=release; shift ;;
        --lint) lint=1; shift ;;
        --out) out="${2:?--out needs a folder}"; shift 2 ;;
        -h|--help) sed -n '2,16p' "$0"; exit 0 ;;
        *) die "unknown argument $1 (--help)" ;;
    esac
done
py="${PYTHON:-python3}"
if [ -z "$game" ]; then
    echo "build_apk: no game: --game <base game title ID>. The profiles:" >&2
    "$py" "$repo/dm/games/game.py" list | awk -F'\t' '{printf "  %s  %s\n", $1, $3}' >&2
    exit 1
fi
[[ "$game" =~ ^[0-9A-Fa-f]{16}$ ]] || die "--game $game is not a 16-digit title ID"
game="$(printf '%s' "$game" | tr a-f A-F)"
label="$("$py" "$repo/dm/games/game.py" list | awk -F'\t' -v g="$game" '$1 == g { print $3 }')"
[ -n "$label" ] || die "no profile dm/games/$game (dm/games/game.py list names them)"
case "$transport" in process|inproc) ;; *) die "--transport must be process or inproc" ;; esac
case "$gfx" in vk|null) ;; *) die "--gfx must be vk or null" ;; esac

export ANDROID_NDK_HOME="${ANDROID_NDK_HOME:-/opt/ndk/android-ndk-r27c}"
[ -d "$ANDROID_NDK_HOME/toolchains/llvm/prebuilt" ] || die "no NDK at $ANDROID_NDK_HOME (set ANDROID_NDK_HOME)"
export ANDROID_HOME="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-/opt/android-sdk}}"
[ -f "$ANDROID_HOME/platforms/android-35/android.jar" ] || die "no Android SDK platform 35 under $ANDROID_HOME (sdkmanager --sdk_root=$ANDROID_HOME \"platforms;android-35\" \"build-tools;35.0.0\")"
ls "$ANDROID_HOME/build-tools" 2>/dev/null | grep -q . || die "no build-tools under $ANDROID_HOME (sdkmanager \"build-tools;35.0.0\")"
command -v java >/dev/null || die "no java on PATH (a JDK 17 or later)"
gradle="${GRADLE:-$(command -v gradle || true)}"
[ -n "$gradle" ] || die "no gradle on PATH (Gradle 8.13 up to 9.5; or GRADLE=<path to bin/gradle>)"
# The Android Gradle Plugin 8.13.2 needs Gradle 8.13 and stops at 9.5 (9.6 removed an internal API it uses): say so here, not as a plugin error from deep inside Gradle
gradle_v="$("$gradle" --version 2>/dev/null | sed -n 's/^Gradle \([0-9][0-9]*\)\.\([0-9][0-9]*\).*/\1 \2/p' | head -1)"
[ -n "$gradle_v" ] || die "cannot read the version of $gradle"
read -r gradle_major gradle_minor <<< "$gradle_v"
gradle_n=$((gradle_major * 100 + gradle_minor))
{ [ "$gradle_n" -ge 813 ] && [ "$gradle_n" -le 905 ]; } || die "$gradle is Gradle $gradle_major.$gradle_minor; the app's Android Gradle Plugin 8.13.2 needs Gradle 8.13 up to 9.5 (set GRADLE=<path to bin/gradle> to another one)"
export GRADLE_USER_HOME="${GRADLE_USER_HOME:-$app/.gradle-home}"
export ANDROID_USER_HOME="${ANDROID_USER_HOME:-$app/.android-home}"

echo "== native: the host ($game, $transport transport, $gfx graphics) and the JNI library"
jni="$app/build/native/$game-$transport"
make -C "$app/native" GAME="$game" TRANSPORT="$transport" GFX="$gfx" NDK="$ANDROID_NDK_HOME" OUT="$jni"
for f in libdmapp.so libdmhost.so; do [ -s "$jni/jniLibs/arm64-v8a/$f" ] || die "native build made no $f"; done

echo "== APK ($variant)"
task="assemble$(tr a-z A-Z <<< "${variant:0:1}")${variant:1}"
tasks=("$task"); [ "$lint" = 1 ] && tasks+=("lint$(tr a-z A-Z <<< "${variant:0:1}")${variant:1}")
"$gradle" -p "$app" --no-daemon --console=plain "${tasks[@]}" \
    -PdmGame="$game" -PdmLabel="$label" -PdmTransport="$transport" -PdmJniLibs="$jni/jniLibs" -PdmPython="$py"

apk_dir="$app/build/outputs/apk/$variant"
if [ "$variant" = debug ]; then apk="$apk_dir/nxnative-android-debug.apk"; else apk="$apk_dir/nxnative-android-release-unsigned.apk"; fi
[ -f "$apk" ] || die "Gradle made no $apk"
mkdir -p "$out"
dest="$out/$game.apk"; [ "$variant" = release ] && dest="$out/$game-unsigned.apk"
cp "$apk" "$dest"
bt="$(ls -d "$ANDROID_HOME"/build-tools/* | sort -V | tail -1)"
unzip -l "$dest" | grep -q "lib/arm64-v8a/libdmhost.so" || die "$dest has no lib/arm64-v8a/libdmhost.so"
unzip -l "$dest" | grep -q "assets/THIRD_PARTY_NOTICES.txt" || die "$dest has no assets/THIRD_PARTY_NOTICES.txt (the licence notices, dm/android/app/notices)"
if [ "$variant" = debug ]; then
    "$bt/apksigner" verify --print-certs "$dest" | sed -n '1,2p' || die "apksigner does not verify $dest"
    echo "built $dest (debug-signed with $ANDROID_USER_HOME/debug.keystore)"
else
    echo "built $dest (unsigned)"
fi
