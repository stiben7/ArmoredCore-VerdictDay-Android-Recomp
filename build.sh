#!/bin/bash
# Build recompiled PPU + SPU code + runtime for arm64 Android (static lib + adb test executable).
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
ls "$GEN"/ppu_*.c "$GEN"/spu/*.c runtime/*.c | xargs -P "$J" -I{} sh -c 'o=build/obj/$(basename {} .c).o; dep=runtime/ppu.h; case {} in */ppu_*) ;; */spu/*) dep=runtime/spu.h;; *) dep="runtime/rt.h runtime/spu_rt.h runtime/spu.h runtime/rsx.h runtime/rsx_shader.h runtime/gl_api.h runtime/input.h runtime/platform.h";; esac; stale=0; for d in {} $dep; do [ $d -nt "$o" ] && stale=1; done; if [ ! -f "$o" ] || [ $stale = 1 ]; then "$CC" $CFLAGS -c {} -o "$o" && echo "  $o"; fi'
rm -f "$OUT"
"$AR" rcs "$OUT" $(ls build/obj/*.o | grep -v '/main.o$')
ls -la "$OUT"
# command-line test binary for adb (push with the game files and run from /data/local/tmp)
"$CC" --target=aarch64-linux-android30 -o build/acvd-arm64 build/obj/main.o "$OUT" -lm -lEGL -landroid -laaudio
ls -la build/acvd-arm64
