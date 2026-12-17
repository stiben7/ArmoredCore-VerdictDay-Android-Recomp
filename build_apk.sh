#!/bin/bash
# Build the Android app -> build/apk/acvd.apk (debug-signed). Needs gen/ (recompiled code from your own copy).
# The APK contains code generated from the game: keep it to yourself, never upload it.
#   ICON_SRC=<disc>/PS3_GAME/ICON0.PNG ./build_apk.sh
set -euo pipefail
cd "$(dirname "$0")"
NDK=${NDK:-/c/android-ndk-r30}
SDK=${ANDROID_SDK:-$(cygpath -u "$LOCALAPPDATA")/Android/Sdk}
BT=$SDK/build-tools/36.0.0
PLATFORM=$SDK/platforms/android-37.0/android.jar
export JAVA_HOME="${JAVA_HOME:-/c/Program Files/Android/Android Studio/jbr}"
export PATH="$JAVA_HOME/bin:$PATH"
GLUE=$NDK/sources/android/native_app_glue
export CC="$NDK/toolchains/llvm/prebuilt/windows-x86_64/bin/clang.exe"
export CFLAGS="--target=aarch64-linux-android30 -O2 -g1 -fPIC -fvisibility=hidden -fno-strict-aliasing -fwrapv -ffp-contract=off -w -Iruntime -Igen -I$GLUE -Ithird_party/vulkan-headers/include"
OUT=build/apk
mkdir -p $OUT/obj $OUT/lib/arm64-v8a $OUT/res/mipmap-xhdpi
ls gen/ppu_*.c gen/spu/*.c runtime/*.c android/main.c "$GLUE/android_native_app_glue.c" | xargs -P "${J:-$(nproc)}" -I{} sh -c '
  o='$OUT'/obj/$(basename $(dirname {}))_$(basename {} .c).o; s=0; [ -f $o ] || s=1; [ {} -nt $o ] && s=1
  case {} in gen/ppu_*) d=runtime/ppu.h;; gen/spu/*) d=runtime/spu.h;; *) d="$(ls runtime/*.h)";; esac
  for h in $d; do [ $h -nt $o ] && s=1; done
  [ $s = 0 ] || { x=; [ {} = runtime/main.c ] && x=-Dmain=acvd_main; "$CC" $CFLAGS $x -c {} -o $o || { echo "FAILED {}"; exit 255; }; }'
DEPS=build/deps/android
[ -f $DEPS/adrenotools/libadrenotools.so ] || tools/build_deps.sh android
[ $OUT/obj/gfx_spirv.o -nt runtime/gfx_spirv.cpp ] || "${CC%clang.exe}clang++.exe" --target=aarch64-linux-android30 -std=c++17 -O2 -w -fPIC -fvisibility=hidden \
  -fno-exceptions -fno-rtti -Ithird_party/glslang -I$DEPS/inc -c runtime/gfx_spirv.cpp -o $OUT/obj/gfx_spirv.o
"${CC%clang.exe}clang++.exe" --target=aarch64-linux-android30 -static-libstdc++ -shared -o $OUT/libacvd.sym.so $OUT/obj/*.o $DEPS/libglslang.a -u ANativeActivity_onCreate \
  -landroid -llog -laaudio -lm -Wl,--no-undefined -Wl,-z,max-page-size=16384
"${CC%clang.exe}llvm-strip.exe" -o $OUT/lib/arm64-v8a/libacvd.so $OUT/libacvd.sym.so
# libadrenotools and its hooks: for a custom Vulkan driver (driver.zip next to the game)
for l in libadrenotools.so src/hook/libhook_impl.so src/hook/libmain_hook.so; do
  "${CC%clang.exe}llvm-strip.exe" -o $OUT/lib/arm64-v8a/$(basename $l) $DEPS/adrenotools/$l
done
python -I - "${ICON_SRC:-}" $OUT/res/mipmap-xhdpi/ic_launcher.png <<'PY'
import sys
from PIL import Image
im = Image.new('RGBA', (192, 192), (12, 14, 18, 255))
if sys.argv[1]:
    s = Image.open(sys.argv[1]).convert('RGBA')
    s.thumbnail((192, 192))
    im.paste(s, ((192 - s.width) // 2, (192 - s.height) // 2), s)
im.save(sys.argv[2])
PY
# Java layer (text entry) -> classes.dex
mkdir -p $OUT/classes
javac -nowarn -source 8 -target 8 -cp "$PLATFORM" -d $OUT/classes $(find android/java -name '*.java') 2>&1 | grep -v "warning\|^Note" || true
(cd $OUT && jar cf classes.jar -C classes . && MSYS2_ARG_CONV_EXCL='/c' cmd /c "$(cygpath -w "$BT/d8.bat")" --min-api 30 --lib "$(cygpath -w "$PLATFORM")" --output . classes.jar)
"$BT/aapt2.exe" compile --dir $OUT/res -o $OUT/res.zip
"$BT/aapt2.exe" link -o $OUT/unsigned.apk --manifest android/AndroidManifest.xml -I "$PLATFORM" $OUT/res.zip
(cd $OUT && jar uf unsigned.apk lib/arm64-v8a/*.so classes.dex)
"$BT/zipalign.exe" -f -p 4 $OUT/unsigned.apk $OUT/aligned.apk
MSYS2_ARG_CONV_EXCL='/c' cmd /c "$(cygpath -w "$BT/apksigner.bat")" sign --ks "$(cygpath -w ~/.android/debug.keystore)" --ks-pass pass:android \
  --out "$(cygpath -w $OUT/acvd.apk)" "$(cygpath -w $OUT/aligned.apk)"
ls -la $OUT/acvd.apk
