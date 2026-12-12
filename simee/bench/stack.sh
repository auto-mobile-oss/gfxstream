#!/usr/bin/env bash
# Build what simee/bench/bench.py runs the renderer with, into DIR:
#
#   simee/bench/stack.sh DIR LIBDIR
#
#   DIR/kumquat                  rutabaga's virtio-gpu server, which links libgfxstream_backend
#   DIR/libvulkan_gfxstream.so   Mesa's gfxstream guest Vulkan driver, speaking to kumquat
#   DIR/vkbench                  the workloads
#   DIR/layer/                   the layer that takes the host driver's work out
#   DIR/libcount.so              counts the server's calls into libc
#
# LIBDIR holds a libgfxstream_backend.so to link kumquat against; at run time LD_LIBRARY_PATH picks
# the one to measure. The first two are built once and kept: delete DIR to rebuild them.
#
# Needs (Ubuntu 24.04): rustup, ninja-build, pkg-config, python3-venv, bison, flex, clang,
# libclang-dev, libdrm-dev, libvulkan-dev, glslang-tools.
set -euo pipefail

RUTABAGA=9f22cc994019486a03086992609c0aa4769ae4b0
MESA=6e4a77089e1db6cb6269ec694de3a1a131f96689
export RUSTUP_TOOLCHAIN=1.88.0

here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "${1:?usage: stack.sh DIR LIBDIR}"
dir=$(cd "$1" && pwd)
lib=$(cd "${2:?usage: stack.sh DIR LIBDIR}" && pwd)

fetch() { # URL SHA DIR
  git init -q "$3"
  git -C "$3" fetch -q --depth 1 "$1" "$2"
  git -C "$3" checkout -q FETCH_HEAD
}

if [[ ! -x $dir/kumquat || ! -f $dir/libvulkan_gfxstream.so ]]; then
  rustup toolchain install "$RUSTUP_TOOLCHAIN" --profile minimal --component rustfmt
fi

if [[ ! -x $dir/kumquat ]]; then
  fetch https://github.com/magma-gpu/rutabaga_gfx "$RUTABAGA" "$dir/src/rutabaga"
  (
    cd "$dir/src/rutabaga"
    # gfxstream_unstable: the entry points upstream has had since 2024, fence export among them.
    GFXSTREAM_PATH=$lib RUSTFLAGS="--cfg gfxstream_unstable" \
      CARGO_RESOLVER_INCOMPATIBLE_RUST_VERSIONS=fallback \
      cargo build --release -p kumquat_virtio --features gfxstream
  )
  cp "$dir/src/rutabaga/target/release/kumquat" "$dir/kumquat"
fi

if [[ ! -f $dir/libvulkan_gfxstream.so ]]; then
  cargo install --locked --root "$dir/tools" bindgen-cli@0.71.1
  python3 -m venv "$dir/tools/venv"
  "$dir/tools/venv/bin/pip" install -q meson==1.12.1 mako pyyaml packaging
  fetch https://gitlab.freedesktop.org/mesa/mesa.git "$MESA" "$dir/src/mesa"
  PATH=$dir/tools/venv/bin:$dir/tools/bin:$PATH
  meson setup "$dir/src/mesa/build" "$dir/src/mesa" -Dbuildtype=release \
    -Dvulkan-drivers=gfxstream -Dgallium-drivers= -Dplatforms= -Dvirtgpu_kumquat=true \
    -Dopengl=false -Dllvm=disabled -Drust_std=2021
  meson compile -C "$dir/src/mesa/build"
  cp "$dir/src/mesa/build/src/gfxstream/guest/vulkan/libvulkan_gfxstream.so" "$dir/"
fi
rm -rf "${dir:?}/src" "${dir:?}/tools"

# The rest comes from this directory, so it is never a kept copy.
gen=$dir/gen
mkdir -p "$gen" "$dir/layer"
glslangValidator -V --quiet --vn draw_vert -o "$gen/draw_vert.h" "$here/draw.vert"
glslangValidator -V --quiet --vn draw_frag -o "$gen/draw_frag.h" "$here/draw.frag"
glslangValidator -V --quiet --vn train_comp -o "$gen/train_comp.h" "$here/train.comp"
cat "$gen/draw_vert.h" "$gen/draw_frag.h" "$gen/train_comp.h" >"$gen/shaders.h"
headers=$here/../../third_party/vulkan/include
cc -std=gnu11 -O2 -Wall -Wextra -I"$gen" -I"$headers" "$here/vkbench.c" -o "$dir/vkbench" -ldl
cc -std=gnu11 -O2 -Wall -Wextra -fvisibility=hidden -fPIC -shared -I"$headers" \
  "$here/null_layer.c" -o "$dir/layer/libnull_layer.so"
cp "$here/null_layer.json" "$dir/layer/"
cc -std=gnu11 -O2 -Wall -Wextra -fno-builtin -fvisibility=hidden -fPIC -shared \
  "$here/count.c" -o "$dir/libcount.so" -ldl -lpthread
