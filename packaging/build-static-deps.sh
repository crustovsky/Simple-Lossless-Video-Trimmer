#!/usr/bin/env bash
# Build static libs for the self-contained release binary: glfw, libepoxy,
# ffmpeg (libraries only, for libmpv), libass, libplacebo, libmpv. Installs
# into build/static-deps; configure the app against it with
#
#   PKG_CONFIG_PATH=build/static-deps/lib/pkgconfig \
#     cmake -B build-static -G Ninja -DTRIMMER_STATIC_DEPS=ON
#
# Leaf dependencies stay dynamic on purpose: glibc, GL (loaded at runtime
# by epoxy/glfw), fontconfig/freetype/harfbuzz/fribidi (libass), alsa +
# pulse client libs, dbus (file dialogs), zlib. All of these ship with any
# desktop distro. mpv is built without x11/wayland/vulkan: the app renders
# through the libmpv render API into its own GL context, so mpv needs no
# windowing of its own.
#
# Build deps (ubuntu-24.04 names): build-essential meson ninja-build nasm
# pkg-config cmake curl ca-certificates python3-jinja2 libx11-dev
# libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev libwayland-dev
# wayland-protocols libxkbcommon-dev libfreetype-dev libfribidi-dev
# libharfbuzz-dev libfontconfig-dev libasound2-dev zlib1g-dev
# libgl-dev libegl-dev libgles-dev

set -euo pipefail

GLFW_VER=3.4
EPOXY_VER=1.5.10
FFMPEG_VER=7.1
LIBASS_VER=0.17.3
LIBPLACEBO_VER=7.349.0
MPV_VER=0.39.0

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PREFIX="$ROOT/build/static-deps"
WORK="$PREFIX/src"
JOBS="$(nproc)"
export PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig"

mkdir -p "$WORK"

fetch() {  # fetch <url> -> extracted dir name printed by tar
    local url="$1" tarball="$WORK/${1##*/}"
    [ -f "$tarball" ] || curl -fsSL --retry 3 --retry-all-errors -o "$tarball" "$url"
    tar -xf "$tarball" -C "$WORK"
}

done_marker() { echo "$PREFIX/.done-$1"; }

build_glfw() {
    fetch "https://github.com/glfw/glfw/archive/refs/tags/$GLFW_VER.tar.gz"
    cmake -S "$WORK/glfw-$GLFW_VER" -B "$WORK/glfw-build" -G Ninja \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$PREFIX" \
        -DCMAKE_INSTALL_LIBDIR=lib -DBUILD_SHARED_LIBS=OFF \
        -DGLFW_BUILD_EXAMPLES=OFF -DGLFW_BUILD_TESTS=OFF -DGLFW_BUILD_DOCS=OFF
    cmake --build "$WORK/glfw-build" -j "$JOBS"
    cmake --install "$WORK/glfw-build"
}

build_epoxy() {
    fetch "https://download.gnome.org/sources/libepoxy/${EPOXY_VER%.*}/libepoxy-$EPOXY_VER.tar.xz"
    meson setup "$WORK/epoxy-build" "$WORK/libepoxy-$EPOXY_VER" \
        --prefix="$PREFIX" --libdir=lib --buildtype=release \
        --default-library=static -Dtests=false
    ninja -C "$WORK/epoxy-build" -j "$JOBS" install
}

build_ffmpeg() {
    fetch "https://ffmpeg.org/releases/ffmpeg-$FFMPEG_VER.tar.xz"
    # --disable-autodetect keeps the build identical whatever dev libs the
    # machine happens to have (no vaapi/bluray/jack/... creep); zlib is
    # re-enabled explicitly (matroska, png). Software decode only.
    (cd "$WORK/ffmpeg-$FFMPEG_VER" && ./configure \
        --prefix="$PREFIX" --enable-gpl --enable-static --disable-shared \
        --enable-pic --disable-programs --disable-doc --disable-debug \
        --disable-autodetect --enable-zlib)
    make -C "$WORK/ffmpeg-$FFMPEG_VER" -j "$JOBS" install
}

build_libass() {
    fetch "https://github.com/libass/libass/releases/download/$LIBASS_VER/libass-$LIBASS_VER.tar.xz"
    (cd "$WORK/libass-$LIBASS_VER" && ./configure \
        --prefix="$PREFIX" --libdir="$PREFIX/lib" \
        --enable-static --disable-shared --with-pic \
        --disable-libunibreak)
    make -C "$WORK/libass-$LIBASS_VER" -j "$JOBS" install
}

build_libplacebo() {
    if [ ! -d "$WORK/libplacebo" ]; then
        git clone --depth 1 --branch "v$LIBPLACEBO_VER" --recurse-submodules \
            https://github.com/haasn/libplacebo.git "$WORK/libplacebo"
    fi
    meson setup "$WORK/libplacebo-build" "$WORK/libplacebo" \
        --prefix="$PREFIX" --libdir=lib --buildtype=release \
        --default-library=static \
        -Dvulkan=disabled -Dopengl=enabled -Ddemos=false \
        -Dshaderc=disabled -Dglslang=disabled -Dlcms=disabled \
        -Dlibdovi=disabled
    ninja -C "$WORK/libplacebo-build" -j "$JOBS" install
}

build_mpv() {
    fetch "https://github.com/mpv-player/mpv/archive/refs/tags/v$MPV_VER.tar.gz"
    meson setup "$WORK/mpv-build" "$WORK/mpv-$MPV_VER" \
        --prefix="$PREFIX" --libdir=lib --buildtype=release \
        --default-library=static \
        -Dlibmpv=true -Dcplayer=false \
        -Dlua=disabled -Djavascript=disabled -Dlibarchive=disabled \
        -Dx11=disabled -Dwayland=disabled -Ddrm=disabled -Dvulkan=disabled \
        -Degl=disabled -Dgbm=disabled \
        -Dalsa=enabled -Dpulse=disabled -Dpipewire=disabled -Djack=disabled \
        -Dsdl2=disabled -Dsndio=disabled -Dopenal=disabled \
        -Duchardet=disabled -Dvdpau=disabled -Dvaapi=disabled \
        -Dlibbluray=disabled -Ddvdnav=disabled -Dcdda=disabled \
        -Drubberband=disabled -Dlcms2=disabled -Dzimg=disabled \
        -Dsixel=disabled -Dvapoursynth=disabled \
        -Dmanpage-build=disabled
    ninja -C "$WORK/mpv-build" -j "$JOBS" install
}

for step in glfw epoxy ffmpeg libass libplacebo mpv; do
    if [ -f "$(done_marker $step)" ]; then
        echo "== $step: already built, skipping"
        continue
    fi
    echo "== building $step"
    "build_$step"
    touch "$(done_marker $step)"
done

echo "== static deps ready in $PREFIX"
