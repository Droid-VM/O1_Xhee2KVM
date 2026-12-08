#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
#
# Build xhee2kvm.ko for the two kernel series an XRING O1 runs, in the DDK docker
# images.  Output layout: dist/<kmi>/xhee2kvm.ko, <kmi> being the directory
# DroidVM keeps a kernel's modules in (usr/lib/modules/<kmi>/).
#
#   android15-6.6    HyperOS 3
#   android17-6.18   HyperOS 4
#
#   ./build.sh arm64             # both (the module is aarch64-only)
#   ./build.sh android17-6.18    # one of them
#
# Requires docker (the DDK images carry the kernel headers + clang per KMI).
#
# The phone's kernel takes a module by the versions of the symbols it imports, so
# the image has to hold a kernel of the phone's KMI generation (android17-6.18 on
# HyperOS 4.0.5: generation 5).  DDK_IMAGE_ANDROID15_6_6 and
# DDK_IMAGE_ANDROID17_6_18 name another image.
#
# Without docker, against a kernel tree that is through "make modules_prepare":
#
#   KDIR=<kernel source> [KOUT=<its output directory>] [CLANG_BIN=<clang's bin>] \
#       ./build.sh android17-6.18
#
# XK_ABI=<header> adds a compile-time check of the tree's structure layouts
# (abi-check.c, Kbuild).
set -euo pipefail
cd "$(dirname "$0")"
OUT=dist
MOD=xhee2kvm
KMIS="android15-6.6 android17-6.18"

die() { echo "build.sh: $*" >&2; exit 1; }

kmi_image() {
  case "$1" in
    android15-6.6)  echo "${DDK_IMAGE_ANDROID15_6_6:-ghcr.io/ylarod/ddk-min:android15-6.6-20261202}" ;;
    android17-6.18) echo "${DDK_IMAGE_ANDROID17_6_18:-ghcr.io/ylarod/ddk-min:android17-6.18-20260828}" ;;
    *) return 1 ;;
  esac
}

# build_tree <destination>: build against the tree in KDIR (its objects in KOUT
# where that is another directory), from a copy of the sources, so that nothing
# is written among them.
build_tree() {
  local dest="$1"
  SCRATCH=$(mktemp -d)
  trap 'rm -rf "${SCRATCH:?}"' EXIT
  cp ./*.c ./*.h ./*.S Kbuild "$SCRATCH/"
  make -C "$KDIR" ${KOUT:+O="$KOUT"} M="$SCRATCH" ARCH=arm64 LLVM=1 LLVM_IAS=1 \
    XK_ABI="${XK_ABI:-}" -j"$(nproc)" modules
  # A module with its debug sections is refused by the loader on these kernels.
  llvm-strip -d "$SCRATCH/$MOD.ko"
  mkdir -p "$dest"
  cp "$SCRATCH/$MOD.ko" "$dest/$MOD.ko"
}

# build_mod <kmi>: build_tree in the series' DDK image.
build_mod() {
  local kmi="$1" img
  img=$(kmi_image "$kmi")
  echo ">>> building ${MOD}.ko for ${kmi} in ${img}"
  mkdir -p "${OUT}/${kmi}"
  docker run --rm \
    -v "${PWD}:/src:ro" \
    -v "${PWD}/${OUT}/${kmi}:/out" \
    -e OWNER="$(id -u):$(id -g)" \
    "${img}" bash -lc '
      set -e
      export KDIR=/opt/ddk/kdir/$(ls /opt/ddk/kdir)
      export PATH=$(ls -d /opt/ddk/clang/clang-*)/bin:$PATH
      cd /src && bash ./build.sh --tree /out
      chown "$OWNER" /out/'"${MOD}"'.ko
    '
}

case "${1:-arm64}" in
  --tree)            [ $# -eq 2 ] && [ -n "${KDIR:-}" ] || die "--tree <destination>, with KDIR set"
                     build_tree "$2"; exit 0 ;;
  arm64|aarch64|all) set -- $KMIS ;;
  android*)          kmi_image "$1" > /dev/null || die "no build for $1 (there is one for each of: $KMIS)"
                     set -- "$1" ;;
  *)                 echo "usage: $0 [arm64|${KMIS// /|}]" >&2; exit 2 ;;
esac

for kmi in "$@"; do
  rm -f "${OUT:?}/${kmi:?}/${MOD:?}.ko"
  if [ -n "${KDIR:-}" ]; then
    [ $# -eq 1 ] || die "KDIR is one kernel's tree: name the one series to build for"
    [ -z "${CLANG_BIN:-}" ] || export PATH="$CLANG_BIN:$PATH"
    echo ">>> building ${MOD}.ko for ${kmi} against ${KOUT:-$KDIR}"
    build_tree "${OUT}/${kmi}"
  else
    build_mod "$kmi"
  fi
  [ -f "${OUT}/${kmi}/${MOD}.ko" ] || die "${kmi}: no ${MOD}.ko came out"
  echo "OK: ${OUT}/${kmi}/${MOD}.ko ($(wc -c < "${OUT}/${kmi}/${MOD}.ko" | tr -d ' ') bytes)"
done
echo "Done. Modules in ${OUT}/"
