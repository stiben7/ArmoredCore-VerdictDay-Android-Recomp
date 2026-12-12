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
export CFLAGS="--target=x86_64-pc-windows-msvc ${OPT:--O1} -g -gcodeview -w -fno-strict-aliasing -fwrapv -ffp-contract=off -Iruntime -Igen"
export INC
mkdir -p build/host
J=${J:-$(nproc)}
ls gen/ppu_*.c runtime/*.c | xargs -P "$J" -I{} sh -c 'o=build/host/$(basename {} .c).o; if [ ! -f "$o" ] || [ {} -nt "$o" ] || [ runtime/rt.h -nt "$o" ]; then eval "\"$CC\" $CFLAGS $INC -c {} -o $o" && echo "  $o"; fi'
"$CC" --target=x86_64-pc-windows-msvc -fuse-ld=link -g -Wl,-stack:67108864 -Wl,-debug \
  -L "$VC/lib/x64" -L "$SDK/Lib/$SV/ucrt/x64" -L "$SDK/Lib/$SV/um/x64" -o build/acvd_host.exe build/host/*.o
ls -la build/acvd_host.exe
