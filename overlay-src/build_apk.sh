#!/usr/bin/env bash
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
PROJ="/root/kmem-toolkit/overlay-build"
NDK_CXX=/opt/android-ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android34-clang++
LLVM_STRIP=/opt/android-ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip
BT=/opt/android-sdk/build-tools/34.0.0
AJAR=/opt/android-sdk/platforms/android-34/android.jar
IMGUI=/opt/imgui

rm -rf "$PROJ"
mkdir -p "$PROJ"
cp -r "$SCRIPT_DIR"/* "$PROJ"/

cd "$PROJ"
mkdir -p build/obj build/lib/arm64-v8a build/gen build/classes build/dex

echo "=== 1. Compile native libkmem_imgui.so (arm64-v8a) ==="
COMMON_CXXFLAGS="-std=c++17 -O2 -Wall -Wextra -fPIC -DIMGUI_IMPL_OPENGL_ES3 -I$IMGUI -I$IMGUI/backends -I$PROJ/jni"
$NDK_CXX $COMMON_CXXFLAGS -c "$IMGUI/imgui.cpp" -o build/obj/imgui.o
$NDK_CXX $COMMON_CXXFLAGS -c "$IMGUI/imgui_draw.cpp" -o build/obj/imgui_draw.o
$NDK_CXX $COMMON_CXXFLAGS -c "$IMGUI/imgui_tables.cpp" -o build/obj/imgui_tables.o
$NDK_CXX $COMMON_CXXFLAGS -c "$IMGUI/imgui_widgets.cpp" -o build/obj/imgui_widgets.o
$NDK_CXX $COMMON_CXXFLAGS -c "$IMGUI/backends/imgui_impl_opengl3.cpp" -o build/obj/imgui_impl_opengl3.o

$NDK_CXX $COMMON_CXXFLAGS -c jni/imgui_overlay.cpp -o build/obj/imgui_overlay.o
$NDK_CXX $COMMON_CXXFLAGS -c jni/ui_search.cpp -o build/obj/ui_search.o
$NDK_CXX $COMMON_CXXFLAGS -c jni/ui_saved.cpp -o build/obj/ui_saved.o
$NDK_CXX $COMMON_CXXFLAGS -c jni/ui_exec.cpp -o build/obj/ui_exec.o
$NDK_CXX $COMMON_CXXFLAGS -c jni/ui_inspect.cpp -o build/obj/ui_inspect.o

$NDK_CXX -shared -Wl,-soname,libkmem_imgui.so \
  build/obj/*.o \
  -landroid -lEGL -lGLESv3 -llog -static-libstdc++ \
  -o build/lib/arm64-v8a/libkmem_imgui.so
$LLVM_STRIP --strip-unneeded build/lib/arm64-v8a/libkmem_imgui.so
ls -lh build/lib/arm64-v8a/libkmem_imgui.so

echo "=== 2. Compile resources & Java -> classes.dex ==="
$BT/aapt2 compile --dir res -o build/res.zip
$BT/aapt2 link -I "$AJAR" \
  --manifest AndroidManifest.xml \
  --java build/gen \
  -o build/base.apk \
  build/res.zip

javac --release 8 -classpath "$AJAR" -d build/classes \
  build/gen/com/kmem/toolkit/R.java \
  src/com/kmem/toolkit/*.java

$BT/d8 --min-api 29 --lib "$AJAR" --output build/dex \
  $(find build/classes -name '*.class')

echo "=== 3. Package, zipalign & sign KMemToolkit.apk ==="
python3 - <<'PY'
import zipfile

with zipfile.ZipFile("build/base.apk", "a", compression=zipfile.ZIP_DEFLATED) as zf:
    zf.write("build/dex/classes.dex", "classes.dex")
    zf.write("build/lib/arm64-v8a/libkmem_imgui.so", "lib/arm64-v8a/libkmem_imgui.so")
PY

$BT/zipalign -f -p 4 build/base.apk build/aligned.apk

KEYSTORE=/root/kmem-toolkit/debug.keystore
if [ ! -f "$KEYSTORE" ]; then
  keytool -genkeypair -v -keystore "$KEYSTORE" \
    -alias kmemtoolkit -keyalg RSA -keysize 2048 -validity 10000 \
    -storepass android -keypass android -dname "CN=KMemToolkit,O=LocalDebug,C=US" >/dev/null 2>&1
fi

$BT/apksigner sign \
  --ks "$KEYSTORE" \
  --ks-key-alias kmemtoolkit \
  --ks-pass pass:android \
  --key-pass pass:android \
  --out build/KMemToolkit.apk \
  build/aligned.apk

$BT/apksigner verify build/KMemToolkit.apk
cp build/KMemToolkit.apk "$ROOT_DIR/KMemToolkit.apk"
ls -lh "$ROOT_DIR/KMemToolkit.apk"
