#!/usr/bin/env bash
# Checks that an edit leaves a source's Apple translation units unchanged, on a machine that cannot build for Apple.
# Preprocesses each file as the Apple builds would (arm64-apple-macos and arm64-apple-ios, __APPLE__ and the TARGET_OS_* values), before (git HEAD) and after
# (the working tree), with every system header replaced by an empty stub, and compares the token streams (-P: no line markers; whitespace normalised).
# Prints SAME or DIFF (with the first lines of the diff) per file and target; exits 1 on any DIFF or on a file it cannot check.
# Usage: dm/host/linux/apple_check.sh <file relative to dm/host> ...   (e.g. hle_album.c ../gfx/nvn/hle_nvn.c)
# The profile header comes from dm/host/gen/$GAME (GAME=<base game title ID>; default: the only profile built there).
# Needs clang (any host target: only the preprocessor runs) and git.
set -u
here=$(cd "$(dirname "$0")" && pwd)
R=$(git -C "$here" rev-parse --show-toplevel) || exit 2
H=$R/dm/host
[ $# -gt 0 ] || { echo "usage: $0 <file relative to dm/host> ..." >&2; exit 2; }
if [ -z "${GAME:-}" ]; then
  profiles=$(cd "$H/gen" 2>/dev/null && ls -d */game_profile.h 2>/dev/null | sed 's,/game_profile.h,,')
  [ "$(printf '%s\n' $profiles | grep -c .)" = 1 ] || { echo "GAME is not set and dm/host/gen does not hold exactly one profile (make -C dm/host game_profile GAME=<id>): ${profiles:-none}" >&2; exit 2; }
  GAME=$profiles
fi
[ -f "$H/gen/$GAME/game_profile.h" ] || { echo "no dm/host/gen/$GAME/game_profile.h: make -C dm/host game_profile GAME=$GAME" >&2; exit 2; }
W=$(mktemp -d "${TMPDIR:-/tmp}/apple_check.XXXXXX") || exit 2
trap 'rm -rf "$W"' EXIT

# The two trees, once: old = HEAD, new = working tree (dm/host, dm/gfx and the Vulkan headers: what a host or graphics source includes)
TREES="dm/host dm/gfx dm/third_party/vulkan-headers"
mkdir -p "$W/old/src" "$W/new/src"
(cd "$R" && git archive HEAD $TREES | tar -x -C "$W/old/src") || exit 2
(cd "$R" && tar -c --exclude=dm/host/gen --exclude='dm/host/tests/build*' --exclude='dm/gfx/*/build*' $TREES | tar -x -C "$W/new/src") || exit 2
for side in old new; do mkdir -p "$W/$side/src/dm/host/gen/X" && cp "$H/gen/$GAME/game_profile.h" "$W/$side/src/dm/host/gen/X/"; done

rc=0
for f in "$@"; do
  for side in old new; do
    [ -f "$W/$side/src/dm/host/$f" ] || { echo "MISSING $f ($side: $([ $side = old ] && echo 'not in HEAD' || echo 'not in the working tree'))"; rc=1; continue 2; }
  done
  for tgt in "arm64-apple-macos14 -DTARGET_OS_OSX=1 -DTARGET_OS_IPHONE=0 -DTARGET_OS_MAC=1" "arm64-apple-ios17 -DTARGET_OS_OSX=0 -DTARGET_OS_IPHONE=1 -DTARGET_OS_MAC=1"; do
    for side in old new; do
      sys=$W/$side/sys; rm -rf "$sys"; mkdir -p "$sys"
      pp() { (cd "$W/$side/src/dm/host" && clang --target=${tgt%% *} ${tgt#* } -nostdinc -isystem "$sys" -I. -Igen/X -I../gfx/nvn/include \
               -I../third_party/vulkan-headers/include -E -P "$f"); }
      # stub every <...> header the file can reach: repeat until the preprocessor stops reporting a missing one
      for _ in $(seq 1 300); do
        err=$(pp 2>&1 >/dev/null | grep -m1 "file not found" | sed -E "s/.*'([^']+)' file not found.*/\1/")
        [ -z "$err" ] && break
        mkdir -p "$sys/$(dirname "$err")"; : > "$sys/$err"
      done
      pp 2>/dev/null | tr -s ' \t' ' ' | sed 's/^ //' | grep -v '^$' > "$W/$side.i"
    done
    if cmp -s "$W/old.i" "$W/new.i"; then echo "SAME  $f (${tgt%% *})"; else echo "DIFF  $f (${tgt%% *})"; diff "$W/old.i" "$W/new.i" | head -20; rc=1; fi
  done
done
exit $rc
