#!/usr/bin/env bash
# An arm64 root holding Mesa's Vulkan drivers (lavapipe, the software one) and the Vulkan loader, for running the arm64 replay test under qemu-user on an x86_64 machine
# (dm/gfx/tests/Makefile.linux check-qemu). Usage: linux/arm64_vk_sysroot.sh <folder>
# The packages come from Ubuntu's arm64 archive (ports.ubuntu.com, the machine's own release: VERSION_CODENAME of /etc/os-release, or CODENAME=), through an apt configuration and
# state of the folder's own (<folder>/apt): the machine's apt sources, its dpkg database and its foreign architectures are not touched, and nothing is installed. apt checks the
# archive's signatures with the machine's Ubuntu keys. Each package (mesa-vulkan-drivers, libvulkan1 and what they depend on, libc6 included) is unpacked with dpkg-deb -x into
# <folder> (no maintainer scripts run); <folder>/lib points at usr/lib, as on a merged-/usr system, so that qemu-user finds the dynamic loader there.
# Needs apt-get and dpkg-deb (Debian or Ubuntu), and the network to ports.ubuntu.com (MIRROR= another arm64 mirror). About 65 MB of packages, 300 MB unpacked.
set -euo pipefail
die() { echo "arm64_vk_sysroot: $*" >&2; exit 1; }
[ $# -eq 1 ] || die "usage: $0 <folder>"
command -v apt-get >/dev/null && command -v dpkg-deb >/dev/null || die "needs apt-get and dpkg-deb (a Debian or Ubuntu machine)"
root="$(mkdir -p "$1" && cd "$1" && pwd)"
codename="${CODENAME:-$(. /etc/os-release && echo "${VERSION_CODENAME:-}")}"
[ -n "$codename" ] || die "no VERSION_CODENAME in /etc/os-release: set CODENAME=<an Ubuntu release, e.g. noble>"
mirror="${MIRROR:-http://ports.ubuntu.com/ubuntu-ports}"
apt="$root/apt"
mkdir -p "$apt/etc/apt/apt.conf.d" "$apt/etc/apt/preferences.d" "$apt/etc/apt/sources.list.d" "$apt/lists/partial" "$apt/archives/partial" "$apt/debs"
: > "$apt/status"
printf 'deb [arch=arm64] %s %s main universe\ndeb [arch=arm64] %s %s-updates main universe\n' "$mirror" "$codename" "$mirror" "$codename" > "$apt/etc/apt/sources.list"
cat > "$apt/apt.conf" <<EOF
Dir "$apt/";
Dir::State::Lists "$apt/lists";
Dir::State::status "$apt/status";
Dir::Cache::Archives "$apt/archives";
APT::Architecture "arm64";
APT::Architectures "arm64";
Dir::Etc::Trusted "/etc/apt/trusted.gpg";
Dir::Etc::TrustedParts "/etc/apt/trusted.gpg.d";
APT::Sandbox::User "root";
EOF
export APT_CONFIG="$apt/apt.conf"
echo "== the arm64 package lists ($mirror $codename)"
apt-get -q update >/dev/null || die "apt-get update failed for $mirror"
pkgs="$(apt-cache depends --recurse --no-recommends --no-suggests --no-conflicts --no-breaks --no-replaces --no-enhances mesa-vulkan-drivers libvulkan1 \
        | grep -v '^[ <]' | sort -u)"
[ -n "$pkgs" ] || die "no mesa-vulkan-drivers for arm64 in $mirror $codename"
echo "== $(wc -w <<< "$pkgs") packages"
(cd "$apt/debs" && apt-get -q download $pkgs >/dev/null) || die "apt-get download failed"
for d in "$apt"/debs/*.deb; do dpkg-deb -x "$d" "$root"; done
[ -e "$root/lib" ] || ln -s usr/lib "$root/lib"
[ -f "$root/usr/share/vulkan/icd.d/lvp_icd.json" ] && [ -e "$root/usr/lib/ld-linux-aarch64.so.1" ] || die "the unpacked root has no lavapipe ICD or no arm64 dynamic loader"
echo "arm64 Vulkan root: $root (VK_SYSROOT=$root)"
