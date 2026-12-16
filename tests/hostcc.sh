#!/bin/bash
# Compile for the Windows host (x86_64, MSVC libs) with the NDK's clang. usage: tests/hostcc.sh out.exe src.c... [flags]
NDK=${NDK:-/c/android-ndk-r30}
BIN="$NDK/toolchains/llvm/prebuilt/windows-x86_64/bin"
VC="C:/Program Files (x86)/Microsoft Visual Studio/2019/BuildTools/VC/Tools/MSVC/14.29.30133"
SDK="C:/Program Files (x86)/Windows Kits/10"
SV=10.0.19041.0
export PATH="/c/Program Files (x86)/Microsoft Visual Studio/2019/BuildTools/VC/Tools/MSVC/14.29.30133/bin/Hostx64/x64:$PATH"
out=$1; shift
"$BIN/clang.exe" --target=x86_64-pc-windows-msvc -fuse-ld=link -mssse3 -O1 -w -fno-strict-aliasing -fwrapv -ffp-contract=off \
  -isystem "$VC/include" -isystem "$SDK/Include/$SV/ucrt" -isystem "$SDK/Include/$SV/um" -isystem "$SDK/Include/$SV/shared" \
  -L "$VC/lib/x64" -L "$SDK/Lib/$SV/ucrt/x64" -L "$SDK/Lib/$SV/um/x64" -o "$out" "$@"
