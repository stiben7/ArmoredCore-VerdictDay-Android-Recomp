#!/bin/bash
# Build recompiled PPU code + runtime for arm64 Android.
# usage: ./build.sh [gen dir] [out .a]   (default gen -> build/libppu.a)
set -e
NDK=${NDK:-/c/android-ndk-r30}
CC="$NDK/toolchains/llvm/prebuilt/windows-x86_64/bin/clang.exe"
AR="$NDK/toolchains/llvm/prebuilt/windows-x86_64/bin/llvm-ar.exe"
GEN=${1:-gen}
OUT=${2:-build/libppu.a}
J=${J:-$(nproc)}
CFLAGS="--target=aarch64-linux-android30 -O2 -fno-strict-aliasing -fwrapv -ffp-contract=off -w -Iruntime -I$GEN"
mkdir -p build/obj
export CC CFLAGS
ls "$GEN"/ppu_*.c runtime/ppu_core.c | xargs -P "$J" -I{} sh -c 'o=build/obj/$(basename {} .c).o; if [ ! -f "$o" ] || [ {} -nt "$o" ]; then "$CC" $CFLAGS -c {} -o "$o" && echo "  $o"; fi'
rm -f "$OUT"
"$AR" rcs "$OUT" build/obj/*.o
ls -la "$OUT"
