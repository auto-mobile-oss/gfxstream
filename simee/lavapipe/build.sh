#!/usr/bin/env bash
# Build lavapipe, Mesa's Vulkan driver for the CPU, for simee on Linux (simee#4157): what
# libgfxstream_backend renders with on a host without a GPU. Mesa and LLVM are releases pinned in
# pins.env; Mesa gets the patches in patches/, in order (each says why), and nothing else.
#
#   simee/lavapipe/build.sh [--work DIR] [--jobs N] [--version V] [all|llvm|build|verify|package]
#
#   all      llvm, build, verify, then package (the default)
#   llvm     LLVM's static libraries for this machine's processor, in DIR/llvm; kept if they are there
#   build    the driver, in DIR/out
#   verify   its exports, the libraries it needs, dma-bufs, and a few drawn frames
#   package  DIR/dist/lavapipe-<V>-linux-<arch>.tar.gz and its .sha256, and the same for the driver
#            with its symbol table, to read crash dumps with
#
# x86_64 and arm64, for the machine it runs on. DIR defaults to ./out-lavapipe, V to
# <Mesa version>-dev. The library needs the glibc and libstdc++ of the machine that builds it;
# releases are built on Ubuntu 22.04.
#
# Needs: clang-15, lld-15, llvm-15, cmake, ninja, pkg-config, bison, flex, curl, libvulkan-dev,
# vulkan-tools, and python3 (3.10 or later) with mako, yaml and packaging.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
src=$(cd "$here/../.." && pwd)
# shellcheck source=pins.env
. "$here/pins.env"
# For Meson.
# shellcheck source=../pins.env
. "$here/../pins.env"

work=$src/out-lavapipe
jobs=$(nproc)
version=$MESA_VERSION-dev
stage=all
while [[ $# -gt 0 ]]; do
  case $1 in
    --work) work=${2:?--work needs a directory} && shift 2 ;;
    --jobs) jobs=${2:?--jobs needs a number} && shift 2 ;;
    --version) version=${2:?--version needs a value} && shift 2 ;;
    all | llvm | build | verify | package) stage=$1 && shift ;;
    *)
      sed -n '2,/^set -/p' "$0" | sed '$d;s/^# \{0,1\}//' >&2
      exit 2
      ;;
  esac
done
suffix=${version#"$MESA_VERSION"-}
if [[ $version != "$MESA_VERSION-$suffix" || ! $suffix =~ ^([0-9]+|dev)$ ]]; then
  echo "lavapipe: version $version must be $MESA_VERSION-<number> or $MESA_VERSION-dev" >&2
  exit 2
fi
mkdir -p "$work/src"
work=$(cd "$work" && pwd)
out=$work/out
lib=$out/lib64/vulkan/libvulkan_lvp.so
# The frames are drawn by the benchmark's client, which loads a driver without the Vulkan loader.
bench=$src/simee/bench

say() { echo "lavapipe: $*" >&2; }
die() {
  say "$*"
  exit 1
}

case "$(uname -s)-$(uname -m)" in
  Linux-x86_64) arch=x86_64 llvm_target=X86 ;;
  Linux-aarch64) arch=arm64 llvm_target=AArch64 ;;
  *) die "Linux on x86_64 or arm64 only" ;;
esac
export CC=clang-15 CXX=clang++-15
export SOURCE_DATE_EPOCH
SOURCE_DATE_EPOCH=$(git -C "$src" log -1 --format=%ct)
prefix_map="-ffile-prefix-map=$work=."

fetch() { # URL SHA256 FILE
  [[ -f $3 ]] || curl --fail --silent --show-error --location --retry 3 --output "$3.part" "$1"
  [[ -f $3 ]] || mv "$3.part" "$3"
  echo "$2  $3" | sha256sum --check --quiet || die "$3 does not match its pinned SHA-256"
}

llvm() {
  if [[ -f $work/llvm/BUILT && $(cat "$work/llvm/BUILT") == "$LLVM_SHA256" ]]; then
    say "LLVM $LLVM_VERSION is built"
    return
  fi
  fetch "$LLVM_URL" "$LLVM_SHA256" "$work/src/llvm.tar.xz"
  rm -rf "$work/src/llvm" "$work/llvm-build" "$work/llvm"
  mkdir -p "$work/src/llvm"
  local top=llvm-project-$LLVM_VERSION.src
  tar -xf "$work/src/llvm.tar.xz" -C "$work/src/llvm" --strip-components=1 \
    "$top/llvm" "$top/cmake" "$top/third-party" "$top/libc" "$top/LICENSE.TXT"
  # RTTI because Mesa's C++ is compiled with it. No zlib, zstd, libxml2 or terminal library: the
  # driver would need them at run time.
  cmake -S "$work/src/llvm/llvm" -B "$work/llvm-build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$work/llvm" -DCMAKE_C_FLAGS="$prefix_map" -DCMAKE_CXX_FLAGS="$prefix_map" \
    -DLLVM_USE_LINKER=lld-15 -DLLVM_TARGETS_TO_BUILD="$llvm_target" -DLLVM_ENABLE_RTTI=ON \
    -DLLVM_ENABLE_ASSERTIONS=OFF -DLLVM_ENABLE_ZLIB=OFF -DLLVM_ENABLE_ZSTD=OFF -DLLVM_ENABLE_LIBXML2=OFF \
    -DLLVM_ENABLE_LIBEDIT=OFF -DLLVM_ENABLE_TERMINFO=OFF -DLLVM_ENABLE_LIBPFM=OFF -DLLVM_ENABLE_BINDINGS=OFF \
    -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_INCLUDE_DOCS=OFF \
    -DLLVM_APPEND_VC_REV=OFF -DLLVM_DISTRIBUTION_COMPONENTS="llvm-headers;llvm-config;llvm-libraries"
  ninja -C "$work/llvm-build" -j "$jobs" install-distribution
  cp "$work/src/llvm/LICENSE.TXT" "$work/llvm/LICENSE.TXT"
  echo "$LLVM_SHA256" >"$work/llvm/BUILT"
  rm -rf "$work/llvm-build"
}

tools() {
  fetch "$MESON_WHEEL_URL" "$MESON_WHEEL_SHA256" "$work/src/meson-$MESON_VERSION-py3-none-any.whl"
  if [[ ! -f $work/meson/mesonbuild/mesonmain.py ]]; then
    python3 -I -c 'import sys, zipfile; zipfile.ZipFile(sys.argv[1]).extractall(sys.argv[2])' \
      "$work/src/meson-$MESON_VERSION-py3-none-any.whl" "$work/meson"
  fi
  if [[ ! -x $work/glslang/bin/glslangValidator ]]; then
    fetch "$GLSLANG_URL" "$GLSLANG_SHA256" "$work/src/glslang.tar.gz"
    rm -rf "$work/src/glslang"
    mkdir -p "$work/src/glslang"
    tar -xf "$work/src/glslang.tar.gz" -C "$work/src/glslang" --strip-components=1
    cmake -S "$work/src/glslang" -B "$work/src/glslang/build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_INSTALL_PREFIX="$work/glslang" -DENABLE_OPT=OFF -DGLSLANG_TESTS=OFF
    ninja -C "$work/src/glslang/build" -j "$jobs" install
    [[ -e $work/glslang/bin/glslangValidator ]] || ln -s glslang "$work/glslang/bin/glslangValidator"
  fi
}

build() {
  [[ -f $work/llvm/BUILT ]] || die "no LLVM in $work/llvm: run the llvm stage first"
  tools
  fetch "$MESA_URL" "$MESA_SHA256" "$work/src/mesa.tar.xz"
  rm -rf "$work/src/mesa" "$work/build"
  mkdir -p "$work/src/mesa"
  tar -xf "$work/src/mesa.tar.xz" -C "$work/src/mesa" --strip-components=1
  local sse2neon=https://raw.githubusercontent.com/DLTcollab/sse2neon/$SSE2NEON_COMMIT
  fetch "$sse2neon/sse2neon.h" "$SSE2NEON_SHA256" "$work/src/sse2neon.h"
  fetch "$sse2neon/LICENSE" "$SSE2NEON_LICENSE_SHA256" "$work/src/sse2neon-LICENSE"
  cp "$work/src/sse2neon.h" "$work/src/mesa/src/util/sse2neon.h"
  local p
  for p in "$here"/patches/*.patch; do
    say "Mesa: $(basename "$p")"
    patch -d "$work/src/mesa" -p1 --forward --batch --quiet <"$p" || die "$(basename "$p") does not apply"
  done

  # Only the two entry points the Vulkan loader and gfxstream look up, and the optional third: LLVM's
  # symbols must not meet those of another LLVM in the process (SwiftShader has one).
  echo "{ global: vk_icd*; local: *; };" >"$work/exports.lds"
  cat >"$work/native.ini" <<EOF
[binaries]
c = 'clang-15'
cpp = 'clang++-15'
c_ld = 'lld-15'
cpp_ld = 'lld-15'
ar = 'llvm-ar-15'
llvm-config = '$work/llvm/bin/llvm-config'
glslangValidator = '$work/glslang/bin/glslangValidator'
EOF
  # libdrm turns dma-bufs on (the SDK's lavapipe is built without it) and zlib the shader cache. Both
  # come from Mesa's own pins and are linked in. X11, though simee reads the frames back: simee asks
  # gfxstream for a native Vulkan swapchain, and gfxstream then needs VK_KHR_xcb_surface (simee#4157).
  # The xcb libraries stay shared, so the driver uses the same copy as the process that owns a window.
  # Mesa only lets libdrm fall back to its wrap when its own allow-fallback-for names it.
  # No --exclude-libs: the entry points come from an archive (liblavapipe_st), and the version
  # script's `local: *` already hides LLVM's symbols.
  local link="-Wl,--version-script=$work/exports.lds"
  PYTHONPATH=$work/meson python3 -m mesonbuild.mesonmain setup "$work/build" "$work/src/mesa" \
    --native-file "$work/native.ini" --force-fallback-for=libdrm,zlib -Dallow-fallback-for=libdrm \
    -Dbuildtype=release -Db_ndebug=true -Dlibdrm:default_library=static -Dzlib:default_library=static \
    "-Dc_args=$prefix_map" "-Dcpp_args=$prefix_map" "-Dc_link_args=$link" "-Dcpp_link_args=$link" \
    -Dvulkan-drivers=swrast -Dgallium-drivers=llvmpipe -Dvulkan-manifest-per-architecture=false -Dplatforms=x11 -Dxlib-lease=disabled -Dvulkan-layers= -Dvideo-codecs= \
    -Dllvm=enabled -Dshared-llvm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled \
    -Degl=disabled -Dgbm=disabled -Dglx=disabled -Dglvnd=disabled -Dgallium-va=disabled \
    -Dshader-cache=enabled -Dzstd=disabled -Dexpat=disabled -Dxmlconfig=disabled -Dspirv-tools=disabled \
    -Dlibunwind=disabled -Dlmsensors=disabled -Dvalgrind=disabled -Dbuild-tests=false
  grep -q '#define HAVE_LIBDRM\|-DHAVE_LIBDRM' "$work/build/build.ninja" || die "Mesa was configured without libdrm"
  # The build calls `python3 -m mesonbuild` again for its generated files, so it needs the path too.
  PYTHONPATH=$work/meson ninja -C "$work/build" -j "$jobs" src/gallium/targets/lavapipe/libvulkan_lvp.so \
    src/gallium/targets/lavapipe/lvp_icd.json

  rm -rf "$out" "$work/symbols"
  mkdir -p "$out/lib64/vulkan" "$out/licenses" "$work/symbols"
  cp "$work/build/src/gallium/targets/lavapipe/libvulkan_lvp.so" "$work/symbols/"
  llvm-strip-15 --strip-unneeded -o "$lib" "$work/symbols/libvulkan_lvp.so"
  python3 -I - "$work/build/src/gallium/targets/lavapipe/lvp_icd.json" "$out/lib64/vulkan/lvp_icd.json" <<'EOF'
import json, sys
icd = json.load(open(sys.argv[1]))
icd["ICD"]["library_path"] = "./libvulkan_lvp.so"
json.dump(icd, open(sys.argv[2], "w"), indent=4, sort_keys=True)
EOF
  cp "$work/src/mesa/docs/license.rst" "$out/licenses/mesa.rst"
  cp "$work/src/mesa/licenses/MIT" "$out/licenses/mesa-MIT.txt"
  cp "$work/llvm/LICENSE.TXT" "$out/licenses/llvm.txt"
  cp "$work/src/sse2neon-LICENSE" "$out/licenses/sse2neon.txt"
  cp "$work"/src/mesa/subprojects/zlib-*/LICENSE "$out/licenses/zlib.txt"
  # libdrm has no license file: the notice is at the top of its sources.
  sed -n '1,/\*\//p' "$work"/src/mesa/subprojects/libdrm-*/xf86drm.c >"$out/licenses/libdrm.txt"
  VERSION=$version python3 -I - "$out/BUILD-INFO.json" <<EOF
import json, os, sys
json.dump({
  "version": os.environ["VERSION"],
  "source": "https://github.com/auto-mobile-oss/gfxstream",
  "commit": "$(git -C "$src" rev-parse HEAD)",
  "mesa": {"version": "$MESA_VERSION", "url": "$MESA_URL", "sha256": "$MESA_SHA256"},
  "mesa_patches": [$(cd "$here/patches" && for p in *.patch; do printf '{"name": "%s", "sha256": "%s"}, ' "$p" "$(sha256sum <"$p" | cut -d' ' -f1)"; done | sed 's/, $//')],
  "sse2neon": {"version": "$SSE2NEON_VERSION", "commit": "$SSE2NEON_COMMIT", "sha256": "$SSE2NEON_SHA256"},
  "llvm": {"version": "$LLVM_VERSION", "url": "$LLVM_URL", "sha256": "$LLVM_SHA256"},
  "os": "linux", "arch": "$arch",
  "library": "lib64/vulkan/libvulkan_lvp.so",
  "compiler": "$($CXX --version | head -n 1)",
}, open(sys.argv[1], "w"), indent=2)
EOF
  (cd "$out" && find . -type f ! -name SHA256SUMS -printf '%P\n' | LC_ALL=C sort | xargs sha256sum >"$work/SHA256SUMS" &&
    mv "$work/SHA256SUMS" SHA256SUMS)
  say "built $lib ($(stat -c %s "$lib") bytes)"
}

verify() {
  [[ -f $lib ]] || die "no $lib: run the build stage first"
  (cd "$out" && sha256sum --check --quiet SHA256SUMS)
  local exported needed name
  exported=$(nm -D --defined-only "$lib" | awk '$2 != "A" { print $3 }' | LC_ALL=C sort | tr '\n' ' ')
  say "exports: $exported"
  for name in vk_icdGetInstanceProcAddr vk_icdNegotiateLoaderICDInterfaceVersion; do
    [[ " $exported" == *" $name "* ]] || die "$name is not exported"
  done
  for name in $exported; do
    [[ $name == vk_icd* ]] || die "exports more than the driver's entry points: $name"
  done
  needed=$(readelf -d "$lib" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p')
  say "needs: $(tr '\n' ' ' <<<"$needed")"
  # Beyond the C and C++ runtimes, only the X client libraries any X11 desktop has.
  needed=$(grep -Ev '^(libstdc\+\+\.so\.6|libm\.so\.6|libgcc_s\.so\.1|libc\.so\.6|ld-linux-.*\.so\.[0-9]+|libpthread\.so\.0|libdl\.so\.2|librt\.so\.1)$' <<<"$needed" |
    grep -Ev '^(libX11\.so\.6|libX11-xcb\.so\.1|libxcb(-(dri3|present|randr|shm|sync|xfixes))?\.so\.[01]|libxshmfence\.so\.1)$' || true)
  [[ -z $needed ]] || die "needs libraries a host may lack: $needed"
  # Ubuntu 22.04's floor: glibc 2.35, libstdc++ 3.4.30 (GCC 12).
  local prefix max too_new
  for prefix in GLIBC:2.35 GLIBCXX:3.4.30 CXXABI:1.3.13; do
    max=${prefix#*:}
    too_new=$(readelf --dyn-syms -W "$lib" | grep -o "${prefix%:*}_[0-9][0-9.]*" | sort -u | sed "s/^[A-Z]*_//" |
      while read -r v; do [[ $(printf '%s\n%s\n' "$v" "$max" | sort -V | tail -n 1) == "$max" ]] || echo "${prefix%:*}_$v"; done || true)
    [[ -z $too_new ]] || die "needs symbol versions above Ubuntu 22.04's (max ${prefix%:*}_$max): $(tr '\n' ' ' <<<"$too_new")"
  done

  local info
  info=$(VK_DRIVER_FILES=$out/lib64/vulkan/lvp_icd.json VK_ICD_FILENAMES=$out/lib64/vulkan/lvp_icd.json vulkaninfo 2>&1) ||
    die "vulkaninfo failed: $(tail -n 5 <<<"$info")"
  grep -m1 deviceName <<<"$info" >&2
  grep -m1 driverInfo <<<"$info" >&2
  grep -q "Mesa $MESA_VERSION (LLVM $LLVM_VERSION)" <<<"$info" || die "not the driver that was built"
  grep -q VK_EXT_external_memory_dma_buf <<<"$info" || die "no dma-bufs"
  # gfxstream's native swapchain asks for these when it creates its instance.
  for name in VK_KHR_surface VK_KHR_xcb_surface; do
    grep -q "$name " <<<"$info" || die "no $name"
  done
  # Exporting them needs /dev/udmabuf, and the driver offers format modifiers only when it can.
  if [[ -r /dev/udmabuf && -w /dev/udmabuf ]]; then
    grep -q VK_EXT_image_drm_format_modifier <<<"$info" || die "can't export dma-bufs"
    say "exports dma-bufs"
  else
    say "can't open /dev/udmabuf here: exporting dma-bufs is not checked"
  fi

  local gen=$work/vkbench
  mkdir -p "$gen"
  "$work/glslang/bin/glslangValidator" -V --quiet --vn draw_vert -o "$gen/draw_vert.h" "$bench/draw.vert"
  "$work/glslang/bin/glslangValidator" -V --quiet --vn draw_frag -o "$gen/draw_frag.h" "$bench/draw.frag"
  $CC -std=gnu11 -O2 -I"$gen" -I"$src/third_party/vulkan/include" "$bench/vkbench.c" -o "$gen/vkbench" -ldl
  MESA_SHADER_CACHE_DISABLE=true "$gen/vkbench" "$lib" 0 0.2 >&2 || die "drawing failed"
  say "verified $lib"
}

archive() { # NAME DIR: a tarball whose bytes follow its contents
  tar -C "$2" --sort=name --owner=0 --group=0 --numeric-owner --mtime="@$SOURCE_DATE_EPOCH" \
    --transform "s,^\.,$1," -cf - . | gzip -n >"$work/dist/$1.tar.gz"
  (cd "$work/dist" && sha256sum "$1.tar.gz" >"$1.tar.gz.sha256")
  say "packaged $work/dist/$1.tar.gz ($(stat -c %s "$work/dist/$1.tar.gz") bytes)"
}

package() {
  [[ -f $out/SHA256SUMS ]] || die "nothing built in $out"
  rm -rf "$work/dist"
  mkdir -p "$work/dist"
  archive "lavapipe-$version-linux-$arch" "$out"
  archive "lavapipe-$version-linux-$arch-symbols" "$work/symbols"
}

if [[ $stage == all ]]; then
  llvm
  build
  verify
  package
else
  "$stage"
fi
