#!/bin/bash
# Third-party code for the Vulkan renderer, kept outside the repo in third_party/ -> build/deps/{host,android}/
#   usage: tools/build_deps.sh host|android
# third_party/glslang         https://github.com/KhronosGroup/glslang          GLSL -> SPIR-V at run time
# third_party/vulkan-headers  https://github.com/KhronosGroup/Vulkan-Headers
# third_party/libadrenotools  https://github.com/bylaws/libadrenotools (with submodules)   custom Adreno drivers, Android only
set -euo pipefail
cd "$(dirname "$0")/.."
NDK=${NDK:-/c/android-ndk-r30}
BIN="$NDK/toolchains/llvm/prebuilt/windows-x86_64/bin"
[ -d third_party/glslang ] || git clone --depth 1 -b 11.0.0 https://github.com/KhronosGroup/glslang third_party/glslang
[ -d third_party/vulkan-headers ] || git clone --depth 1 https://github.com/KhronosGroup/Vulkan-Headers third_party/vulkan-headers
GL=third_party/glslang; OUT=build/deps/$1; mkdir -p $OUT/obj $OUT/inc/glslang
[ -f $OUT/inc/glslang/build_info.h ] || python $GL/build_info.py $GL -i $GL/build_info.h.tmpl -o $OUT/inc/glslang/build_info.h
export CXX="$BIN/clang++.exe"
export F="-std=c++17 -O2 -w -DENABLE_SPIRV -I$GL -I$GL/OGLCompilersDLL -I$OUT/inc"
if [ "$1" = host ]; then
  VC="C:/Program Files (x86)/Microsoft Visual Studio/2019/BuildTools/VC/Tools/MSVC/14.29.30133"
  SDK="C:/Program Files (x86)/Windows Kits/10/Include/10.0.19041.0"
  export F="$F --target=x86_64-pc-windows-msvc -D_HAS_EXCEPTIONS=0 -DGLSLANG_OSINCLUDE_WIN32 -isystem \"$VC/include\" -isystem \"$SDK/ucrt\" -isystem \"$SDK/um\" -isystem \"$SDK/shared\""
  OS=Windows
else
  export F="$F --target=aarch64-linux-android30 -fPIC -fvisibility=hidden -fno-exceptions -fno-rtti -DGLSLANG_OSINCLUDE_UNIX"
  OS=Unix
fi
ls $GL/OGLCompilersDLL/InitializeDll.cpp $GL/glslang/MachineIndependent/*.cpp $GL/glslang/MachineIndependent/preprocessor/*.cpp $GL/glslang/GenericCodeGen/*.cpp \
   $GL/glslang/OSDependent/$OS/ossource.cpp $GL/glslang/CInterface/*.cpp $GL/SPIRV/*.cpp $GL/SPIRV/CInterface/*.cpp |
  xargs -P "${J:-8}" -I{} sh -c 'o='$OUT'/obj/$(echo {} | tr / _).o; [ -f $o ] || eval "\"$CXX\" $F -c {} -o $o" || exit 255'
rm -f $OUT/libglslang.a
"$BIN/llvm-ar.exe" rcs $OUT/libglslang.a $OUT/obj/*.o
if [ "$1" = android ]; then
  A=$OUT/adrenotools
  [ -f $A/build.ninja ] || cmake -S third_party/libadrenotools -B $A -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE=$(cygpath -m "$NDK")/build/cmake/android.toolchain.cmake \
    -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-30 -DANDROID_STL=c++_static -DBUILD_SHARED_LIBS=ON -DCMAKE_POLICY_VERSION_MINIMUM=3.5
  ninja -C $A adrenotools main_hook hook_impl
fi
ls -la $OUT/*.a
