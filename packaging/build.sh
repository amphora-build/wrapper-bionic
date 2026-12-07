#!/usr/bin/env bash
# Build standalone Bionic Android Vulkan HAL wrapper (libvulkan_wrapper.so) for arm64 (API 31+).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

NDK="${1:-${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}}"
if [ -z "$NDK" ] || [ ! -d "$NDK" ]; then
    echo "error: pass Android NDK path or set ANDROID_NDK_HOME" >&2
    exit 1
fi

case "$(uname -s)" in
    Linux*) HOST=linux-x86_64 ;;
    Darwin*) HOST=darwin-x86_64 ;;
    *) echo "error: unsupported host $(uname -s)" >&2; exit 1 ;;
esac

BIN="$NDK/toolchains/llvm/prebuilt/$HOST/bin"
if [ ! -x "$BIN/aarch64-linux-android31-clang" ]; then
    echo "error: no API 31 arm64 compiler in $BIN" >&2
    exit 1
fi

BUILD="${BUILD_DIR:-build-android}"
OUT_DIR="${OUT_DIR:-$ROOT/dist}"
mkdir -p "$BUILD" "$BUILD/pkgconfig-empty" "$OUT_DIR"

cat > "$BUILD/cross.ini" <<EOF
[binaries]
c = '$BIN/aarch64-linux-android31-clang'
cpp = '$BIN/aarch64-linux-android31-clang++'
ar = '$BIN/llvm-ar'
strip = '$BIN/llvm-strip'
pkg-config = 'pkg-config'

[built-in options]
cpp_link_args = ['-static-libstdc++', '-Wl,--as-needed', '-Wl,-z,max-page-size=16384']
c_link_args = ['-Wl,--as-needed', '-Wl,-z,max-page-size=16384']

[properties]
pkg_config_libdir = ['$PWD/$BUILD/pkgconfig-empty']

[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
EOF

if [ ! -f "$BUILD/build.ninja" ]; then
    meson setup "$BUILD" --cross-file "$BUILD/cross.ini" \
        -Dbuildtype=release -Db_ndebug=true \
        -Dplatforms=android -Dplatform-sdk-version=31 -Dandroid-stub=true -Dandroid-strict=false \
        -Dandroid-libbacktrace=disabled \
        -Dvulkan-drivers=wrapper -Dgallium-drivers= -Dvulkan-layers= -Dtools= -Dvideo-codecs= \
        -Dllvm=disabled -Dzstd=disabled -Dlmsensors=disabled -Dperfetto=false \
        -Dglx=disabled -Dgbm=disabled -Degl=disabled -Dgles1=disabled -Dgles2=disabled \
        --force-fallback-for=expat,zlib \
        -Dexpat:default_library=static -Dzlib:default_library=static
fi

ninja -C "$BUILD" src/vulkan/wrapper/libvulkan_wrapper.so

SO="$OUT_DIR/libvulkan_wrapper.so"
"$BIN/llvm-strip" -o "$SO" "$BUILD/src/vulkan/wrapper/libvulkan_wrapper.so"

if command -v patchelf >/dev/null 2>&1; then
    patchelf --remove-rpath "$SO"
fi

READELF="$BIN/llvm-readelf" bash "$ROOT/packaging/check-so.sh" "$SO"

(
    cd "$OUT_DIR"
    shasum -a 256 libvulkan_wrapper.so > SHA256SUMS 2>/dev/null || \
        sha256sum libvulkan_wrapper.so > SHA256SUMS
)
cat "$OUT_DIR/SHA256SUMS"
