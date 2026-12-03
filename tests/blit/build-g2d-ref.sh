#!/bin/sh
#
# Cross-build g2d_ref.c against libg2d
#
# Copyright (c) 2026, Schreibikus
#
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Usage: CC=<aarch64 cross gcc> SYSROOT=<target sysroot with g2d.h, libg2d> \
#        [OUT=<output dir>] build-g2d-ref.sh
#
# Example values (a Yocto build tree):
#   CC=<build>/recipe-sysroot-native/usr/bin/aarch64-poky-linux/aarch64-poky-linux-gcc
#   SYSROOT=<build>/recipe-sysroot
# Builds <OUT>/g2d_ref (OUT defaults to the current directory).

set -eu

if [ -z "${CC:-}" ] || [ -z "${SYSROOT:-}" ]; then
    echo "error: CC and SYSROOT must be set (see usage in this script)" >&2
    exit 2
fi

HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${OUT:-.}
mkdir -p "$OUT"

# shellcheck disable=SC2086  # CC may carry extra arguments
$CC -march=armv8.2-a+crypto -O2 --sysroot="$SYSROOT" \
    "$HERE/g2d_ref.c" -o "$OUT/g2d_ref" -lg2d
echo "built $OUT/g2d_ref"
