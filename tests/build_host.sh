#!/bin/bash
# Build the whole game + runtime as a Windows x64 executable for boot testing on the PC.
# usage: tests/build_host.sh   -> build/acvd_host.exe
set -e
NDK=${NDK:-/c/android-ndk-r30}
BIN="$NDK/toolchains/llvm/prebuilt/windows-x86_64/bin"
VC="C:/Program Files (x86)/Microsoft Visual Studio/2019/BuildTools/VC/Tools/MSVC/14.29.30133"
SDK="C:/Program Files (x86)/Windows Kits/10"
SV=10.0.19041.0
export PATH="/c/Program Files (x86)/Microsoft Visual Studio/2019/BuildTools/VC/Tools/MSVC/14.29.30133/bin/Hostx64/x64:$PATH"
INC="-isystem \"$VC/include\" -isystem \"$SDK/Include/$SV/ucrt\" -isystem \"$SDK/Include/$SV/um\" -isystem \"$SDK/Include/$SV/shared\""
export CC="$BIN/clang.exe"
export CFLAGS="--target=x86_64-pc-windows-msvc ${OPT:--O1} -g -gcodeview -w -fno-strict-aliasing -fwrapv -ffp-contract=off -mssse3 -Iruntime -Igen -Ithird_party/vulkan-headers/include"
export INC
mkdir -p build/host
J=${J:-$(nproc)}
# generated PPU code depends only on ppu.h; runtime and SPU code also on rt.h / spu_rt.h / spu.h
ls gen/ppu_*.c gen/spu/*.c runtime/*.c | xargs -P "$J" -I{} sh -c 'o=build/host/$(basename {} .c).o; dep=runtime/ppu.h; case {} in gen/ppu_*) ;; gen/spu/*) dep=runtime/spu.h;; *) dep="runtime/rt.h runtime/spu_rt.h runtime/spu.h runtime/rsx.h runtime/rsx_shader.h runtime/rsx_tex.h runtime/gfx_vk.h runtime/input.h";; esac; stale=0; [ -f "$o" ] || stale=1; [ {} -nt "$o" ] && stale=1; for d in $dep; do [ $d -nt "$o" ] && stale=1; done; if [ $stale = 1 ]; then eval "\"$CC\" $CFLAGS $INC -c {} -o $o" && echo "  $o"; fi'
[ -f build/deps/host/libglslang.a ] || tools/build_deps.sh host
[ build/host/gfx_spirv.o -nt runtime/gfx_spirv.cpp ] || eval "\"$CC\" --target=x86_64-pc-windows-msvc -std=c++17 -O2 -w -D_HAS_EXCEPTIONS=0 -Ithird_party/glslang -Ibuild/deps/host/inc $INC -c runtime/gfx_spirv.cpp -o build/host/gfx_spirv.o"
"$CC" --target=x86_64-pc-windows-msvc -fuse-ld=link -g -Wl,-stack:67108864 -Wl,-debug \
  -L "$VC/lib/x64" -L "$SDK/Lib/$SV/ucrt/x64" -L "$SDK/Lib/$SV/um/x64" -o build/acvd_host.exe build/host/*.o build/deps/host/libglslang.a -luser32 -lgdi32 -lwinmm -ldbghelp
ls -la build/acvd_host.exe
