#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
JDK="${JDK:-/usr/lib/jvm/java-25-openjdk}"
MC_DIR="${MC_DIR:-$HOME/.minecraft}"
MC_JAR="${MC_JAR:-$HOME/.gradle/caches/fabric-loom/26.3/minecraft-client.jar}"
[ -f "$MC_JAR" ] || MC_JAR="$MC_DIR/versions/26.3/26.3.jar"

if [ -z "${FAPI_JAR:-}" ]; then
  FAPI_JAR="$(ls -1 "$MC_DIR"/mods/fabric-api-*+26.3.jar 2>/dev/null | head -n 1 || true)"
fi
if [ -z "${FAPI_JAR:-}" ] || [ ! -f "$FAPI_JAR" ]; then
  echo "ERROR: fabric-api-*+26.3.jar not found in $MC_DIR/mods (override with FAPI_JAR=...)" >&2
  exit 1
fi
if [ ! -f "$MC_JAR" ]; then
  echo "ERROR: Minecraft 26.3 client jar not found (override with MC_JAR=...)" >&2
  exit 1
fi

BUILD="$ROOT/build"
DEPS="$BUILD/deps"
CLASSES="$BUILD/classes"
NATIVE_OUT="$CLASSES/assets/nv3dvision/native"
DIST="$ROOT/dist"
OUT_JAR="$DIST/nv3dvision-4.8.0+mc26.3.jar"

mkdir -p "$DEPS" "$CLASSES" "$DIST"

# 1. Extract Fabric API & MixinExtras nested jars once for javac classpath
if [ ! -f "$DEPS/.extracted2" ]; then
  unzip -q -o -j -d "$DEPS" "$FAPI_JAR" 'META-INF/jars/*.jar'
  unzip -q -o -j -d "$DEPS" "$MC_DIR/libraries/net/fabricmc/fabric-loader/0.20.1/fabric-loader-0.20.1.jar" 'META-INF/jars/*.jar'
  touch "$DEPS/.extracted2"
fi

CP="$MC_JAR"
CP="$CP:$MC_DIR/libraries/net/fabricmc/fabric-loader/0.20.1/fabric-loader-0.20.1.jar"
CP="$CP:$MC_DIR/libraries/net/fabricmc/sponge-mixin/0.17.5+mixin.0.8.7/sponge-mixin-0.17.5+mixin.0.8.7.jar"
CP="$CP:$MC_DIR/libraries/org/joml/joml/1.10.9/joml-1.10.9.jar"
CP="$CP:$MC_DIR/libraries/com/mojang/brigadier/1.3.11/brigadier-1.3.11.jar"
CP="$CP:$MC_DIR/libraries/com/google/code/gson/gson/2.14.0/gson-2.14.0.jar"
CP="$CP:$MC_DIR/libraries/org/slf4j/slf4j-api/2.0.17/slf4j-api-2.0.17.jar"
CP="$CP:$MC_DIR/libraries/org/lwjgl/lwjgl/3.4.3/lwjgl-3.4.3.jar"
CP="$CP:$MC_DIR/libraries/org/lwjgl/lwjgl-opengl/3.4.3/lwjgl-opengl-3.4.3.jar"
CP="$CP:$MC_DIR/libraries/org/lwjgl/lwjgl-sdl/3.4.3/lwjgl-sdl-3.4.3.jar"
CP="$CP:$MC_DIR/libraries/org/jspecify/jspecify/1.0.0/jspecify-1.0.0.jar"
CP="$CP:$MC_DIR/libraries/it/unimi/dsi/fastutil/8.5.18/fastutil-8.5.18.jar"
for j in "$DEPS"/*.jar; do
  CP="$CP:$j"
done

# 2. Compile Java 25 mod classes with strict -Xlint:all,-classfile -Werror
rm -rf "$CLASSES"
mkdir -p "$CLASSES" "$NATIVE_OUT"
mapfile -t JAVA_FILES < <(find "$ROOT/src/main/java" -name '*.java' | sort)
"$JDK/bin/javac" --release 25 -Xlint:all,-classfile -Werror -cp "$CP" -d "$CLASSES" "${JAVA_FILES[@]}"

# 3. Copy text resources cleanly (keeping src/main/resources free of binary blobs)
cp -r "$ROOT/src/main/resources/." "$CLASSES/"

# 4. Compile native C EGL+USB JNI driver directly into build output with strict -Werror
gcc -O3 -march=native -fPIC -shared -Wall -Wextra -Werror \
  -I"$JDK/include" \
  -I"$JDK/include/linux" \
  -I/usr/include/libusb-1.0 \
  "$ROOT/native/nv3d_mc.c" \
  -o "$NATIVE_OUT/libnv3d_mc.so" \
  -lusb-1.0 -lEGL -lGL -lwayland-client -lm -lpthread -ldl

# 4b. Optionally compile CUDA + TensorRT 10.13 Depth Anything V2 plugin (never bundled in git)
NVCC="${NVCC:-/opt/cuda/bin/nvcc}"
if [ -x "$NVCC" ] && [ -f "$ROOT/native/nv3d_dav2.cu" ]; then
  mkdir -p "$MC_DIR/config/nv3dvision"
  "$NVCC" -O3 -arch="${CUDA_ARCH:-sm_86}" -Xcompiler "-fPIC -Wall -Wextra -Werror" -shared \
    "$ROOT/native/nv3d_dav2.cu" \
    -o "$MC_DIR/config/nv3dvision/libnv3d_dav2.so" -ldl
  echo "Built optional Depth Anything V2 plugin: $MC_DIR/config/nv3dvision/libnv3d_dav2.so"
fi

# 5. Optionally bundle user-supplied nvstusb.fw into local JAR only (never stored in git)
FW_CAND="${NVST_FW:-}"
if [ -z "$FW_CAND" ] && [ -f "$MC_DIR/config/nv3dvision/nvstusb.fw" ]; then
  FW_CAND="$MC_DIR/config/nv3dvision/nvstusb.fw"
elif [ -z "$FW_CAND" ] && [ -f "$HOME/nexigo-stereo/calib/nvstusb.fw" ]; then
  FW_CAND="$HOME/nexigo-stereo/calib/nvstusb.fw"
fi
if [ -n "$FW_CAND" ] && [ -f "$FW_CAND" ]; then
  cp -f "$FW_CAND" "$NATIVE_OUT/nvstusb.fw"
  echo "Bundled local firmware: $FW_CAND"
else
  echo "NOTE: nvstusb.fw not bundled (provide NVST_FW=/path/to/nvstusb.fw or place in $MC_DIR/config/nv3dvision/nvstusb.fw)"
fi

# 6. Package self-contained Fabric mod JAR
rm -f "$OUT_JAR"
"$JDK/bin/jar" cf "$OUT_JAR" -C "$CLASSES" .

echo "BUILD OK: $OUT_JAR ($(stat -c%s "$OUT_JAR") bytes)"
