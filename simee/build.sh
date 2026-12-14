#!/usr/bin/env bash
# Build gfxstream's host renderer (libgfxstream_backend) from this checkout for simee, package it,
# and check it exports what simee's loader (crates/emu-gfxstream in auto-mobile-oss/simee) looks up.
#
#   simee/build.sh [--work DIR] [--jobs N] [--version V] [all|build|verify|package]
#
#   all      build, verify, then package (the default)
#   build    configure and compile in DIR/build, stage DIR/out/lib64
#   verify   the symbols in exports.txt and symbols-<os>.txt, the library's install name or SONAME,
#            and that it links nothing the SDK's lib64 layout lacks
#   package  DIR/dist/gfxstream-backend-<V>-<os>-<arch>.tar.gz and its .sha256
#
# Linux (x86_64, arm64), macOS (arm64, x86_64) and Windows (x86_64, arm64; MSYS2's shell). DIR defaults to ./out-simee. V defaults to
# `git describe`. On Linux two builds of the same commit with the same compiler give the same bytes
# if the sources are at the same path relative to DIR: -ffile-prefix-map keeps DIR's name out of the
# objects, but ThinLTO names some local symbols after that path.
#
# Needs: git, python3, curl, ninja and pkg-config; on macOS Xcode's compiler; on Linux clang-15,
# lld-15, llvm-15 and the development packages for libstdc++, libdrm, libxcb and libx11. Meson is the
# hash-pinned wheel in pins.env. The Vulkan loader, ANGLE and the ICDs are opened at run time, not
# linked.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
src=$(cd "$here/.." && pwd)
# shellcheck source=pins.env
. "$here/pins.env"

work=$src/out-simee
jobs=
version=
stage=all
while [[ $# -gt 0 ]]; do
  case $1 in
    --work) work=${2:?--work needs a directory} && shift 2 ;;
    --jobs) jobs=${2:?--jobs needs a number} && shift 2 ;;
    --version) version=${2:?--version needs a value} && shift 2 ;;
    all | build | verify | package) stage=$1 && shift ;;
    -h | --help)
      sed -n '2,/^set -/p' "$0" | sed '$d;s/^# \{0,1\}//'
      exit 0
      ;;
    *)
      echo "usage: simee/build.sh [--work DIR] [--jobs N] [--version V] [all|build|verify|package]" >&2
      exit 2
      ;;
  esac
done
mkdir -p "$work"
work=$(cd "$work" && pwd)
out=$work/out

say() { echo "gfxstream: $*" >&2; }
die() {
  echo "gfxstream: $*" >&2
  exit 1
}
sha256_of() {
  if command -v sha256sum >/dev/null; then sha256sum "$1" | cut -d' ' -f1; else shasum -a 256 "$1" | cut -d' ' -f1; fi
}

case "$(uname -s)" in
  Linux) os=linux lib_name=libgfxstream_backend.so built=host/libgfxstream_backend.so.0.1.2 ;;
  Darwin) os=macos lib_name=libgfxstream_backend.dylib built=host/libgfxstream_backend.0.dylib ;;
  # MSYS2's shell (UCRT64 on x86_64, CLANGARM64 on arm64): MinGW names the DLL like simee's loader does.
  MINGW* | MSYS* | CYGWIN*) os=windows lib_name=libgfxstream_backend.dll built=host/libgfxstream_backend-0.dll ;;
  *) die "Linux, macOS and Windows (MSYS2) only" ;;
esac
case "$(uname -m)" in
  x86_64 | amd64) arch=x86_64 ;;
  aarch64 | arm64) arch=arm64 ;;
  *) die "unsupported machine $(uname -m)" ;;
esac
if [[ $os == windows ]]; then
  # MSYS2's arm64 shell can report x86_64 for uname (its runtime runs emulated): ask the compiler.
  case "$( (g++ -dumpmachine || clang++ -dumpmachine) 2>/dev/null)" in
    x86_64-*) arch=x86_64 ;;
    aarch64-* | arm64-*) arch=arm64 ;;
    *) die "can't tell the compiler's target" ;;
  esac
fi
lib=$out/lib64/$lib_name
py=python3
command -v python3 >/dev/null || py=python
export SOURCE_DATE_EPOCH
SOURCE_DATE_EPOCH=$(git -C "$src" log -1 --format=%ct)
[[ -n $jobs ]] || jobs=$( (nproc || sysctl -n hw.ncpu) 2>/dev/null || echo 2)
[[ -n $version ]] || version=$(git -C "$src" describe --tags --always --dirty)

meson_ready() {
  if [[ ! -f $work/meson/mesonbuild/mesonmain.py ]]; then
    local wheel=$work/meson-$MESON_VERSION-py3-none-any.whl
    curl --fail --silent --show-error --location --retry 3 --output "$wheel" "$MESON_WHEEL_URL"
    [[ $(sha256_of "$wheel") == "$MESON_WHEEL_SHA256" ]] || die "meson wheel does not match its pinned SHA-256"
    rm -rf "$work/meson"
    "$py" -I -c 'import sys, zipfile; zipfile.ZipFile(sys.argv[1]).extractall(sys.argv[2])' "$wheel" "$work/meson"
  fi
}

build() {
  meson_ready
  export PYTHONPATH=$work/meson
  meson() { "$py" -m mesonbuild.mesonmain "$@"; }
  command -v ninja >/dev/null || die "ninja is not installed"
  [[ $os == windows ]] || command -v pkg-config >/dev/null || die "pkg-config is not installed"
  if [[ $os == linux ]]; then
    for mod in libdrm xcb x11; do
      pkg-config --exists "$mod" || die "pkg-config can't find $mod: install its development package"
    done
    for tool in clang-15 clang++-15 ld.lld-15 llvm-ar-15; do
      command -v "$tool" >/dev/null || die "$tool is not installed: apt-get install clang-15 lld-15 llvm-15"
    done
  fi

  local prefix="-ffile-prefix-map=$src=. -ffile-prefix-map=$work=."
  local options="buildtype=release decoders=auto log-level=error" cxx=clang++ platform=()
  if [[ $os == linux ]]; then
    # ThinLTO over a library that exports only what simee needs; README.md has the reasons and numbers.
    cxx=clang++-15
    export CC=clang-15 CXX=$cxx AR=llvm-ar-15 CC_LD=lld-15 CXX_LD=lld-15
    # The C API, by the patterns of upstream's own host/gfxstream_backend.lds, and simee's C++ names.
    # Upstream links with that file after simee's first pin; lld adds the two up.
    {
      echo "{ global: gfxstream_backend_*; initLibrary; stream_renderer_*;"
      sed -E '/^#|^$/d; s/$/;/' "$here/symbols-linux.txt"
      echo "local: *; };"
    } >"$work/exports.lds"
    # Upstream also hides host/'s symbols when it compiles them, after simee's first pin, and no
    # version script brings those back: this comes later on the command line and wins.
    prefix+=" -fvisibility=default"
    # Nothing replaces the exported names at run time, so calls to them inside the library may be
    # direct, and inlined.
    prefix+=" -fno-semantic-interposition"
    local link="-Wl,--build-id=sha1 -Wl,--version-script=$work/exports.lds -Wl,-Bsymbolic"
    # lld optimizes at -O2 whatever the objects were compiled with, which is -O3.
    platform=("-Dcpp_link_args=$link -Wl,--lto-O3"
      -Db_lto=true -Db_lto_mode=thin "-Db_lto_threads=$jobs")
    options+=" b_lto=thin linker=lld-15 lto-O3 bsymbolic exports=symbols-linux.txt"
  elif [[ $os == windows ]]; then
    # Upstream's own Windows build is MSYS2 GCC (presubmit_meson.yaml); arm64 has only MSYS2's clang.
    # Static, so the DLL needs nothing beside it but Windows: no libstdc++, libgcc or winpthread DLLs.
    cxx=g++
    command -v g++ >/dev/null || cxx=clang++
    platform=("-Dcpp_link_args=-static" "-Dc_link_args=-static")
    options+=" link=-static"
  else
    export MACOSX_DEPLOYMENT_TARGET=${MACOSX_DEPLOYMENT_TARGET:-$MACOS_MIN}
    if [[ -f $src/host/gfxstream_backend_macos.exp ]]; then
      # Upstream after simee's first pin hides host/'s symbols here too, and exports only the C API,
      # with that file. The linker adds a second list to the first. The last letter is in brackets
      # to make each name a pattern: a plain name must exist, also in the programs Meson links to
      # try the compiler.
      sed -nE '/^#|^$|^private /d; s/^(.*)(.)$/_\1[\2]/p' "$here/symbols-macos.txt" >"$work/exports.exp"
      prefix+=" -fvisibility=default"
      # Meson takes the arguments of the language it links with: Objective-C++ if any part is in it.
      platform=("-Dcpp_link_args=-Wl,-exported_symbols_list,$work/exports.exp"
        "-Dobjcpp_link_args=-Wl,-exported_symbols_list,$work/exports.exp")
      options+=" exports=symbols-macos.txt"
    fi
    platform+=("-Dobjc_args=$prefix" "-Dobjcpp_args=$prefix")
  fi
  # Decoders: `auto` is GLES, Vulkan and the composer; `vulkan` alone doesn't compile at simee's
  # first pin (frame_buffer.h includes the GLES compat header).
  local setup=(setup "$work/build" "$src"
    -Dbuildtype=release -Db_ndebug=true -Ddefault_library=shared
    -Dgfxstream-build=host -Ddecoders=auto -Dlog-level=error
    "-Dcpp_args=$prefix" "-Dc_args=$prefix" "${platform[@]}")
  [[ -f $work/build/build.ninja ]] && setup+=(--wipe)
  (cd "$src" && meson "${setup[@]}")
  meson compile -C "$work/build" -j "$jobs"

  rm -rf "$out"
  mkdir -p "$out/lib64"
  # A regular file under the name simee's loader opens (the SDK's lib64 layout).
  cp "$work/build/$built" "$lib"
  if [[ $os == macos ]]; then
    # The SDK's dylib is @rpath/libgfxstream_backend.dylib; match it so its neighbors resolve the same.
    install_name_tool -id @rpath/libgfxstream_backend.dylib "$lib"
    codesign --force --sign - "$lib"
  fi
  cp "$src/LICENSE" "$out/LICENSE"
  [[ -f $src/NOTICE ]] && cp "$src/NOTICE" "$out/NOTICE"
  local cc
  cc=$("$cxx" --version | head -n 1 | tr -d '\r')
  "$py" -I - "$out/BUILD-INFO.json" <<EOF
import json, sys
json.dump({
  "version": "$version",
  "source": "https://github.com/auto-mobile-oss/gfxstream",
  "commit": "$(git -C "$src" rev-parse HEAD)",
  "upstream_base": "$(git -C "$src" merge-base HEAD "$UPSTREAM_BASE" 2>/dev/null || echo "$UPSTREAM_BASE")",
  "os": "$os", "arch": "$arch",
  "library": "lib64/$lib_name",
  "meson": "$MESON_VERSION",
  "compiler": "$cc",
  "options": "$options",
  "macos_min": "${MACOSX_DEPLOYMENT_TARGET:-}",
}, open(sys.argv[1], "w"), indent=2)
EOF
  (cd "$out" && for f in lib64/$lib_name LICENSE BUILD-INFO.json; do echo "$(sha256_of "$f")  $f"; done >SHA256SUMS)
  say "built $lib ($(wc -c <"$lib" | tr -d ' ') bytes, sha256 $(sha256_of "$lib"))"
}

# simee looks names up with dlsym, so they must be exported: functions (T, W) or data (a vtable is V
# or D on Linux, S on macOS). It finds the ones marked `private` in the dylib's own symbol table. nm
# on macOS prefixes each with `_`.
verify() {
  [[ -f $lib ]] || die "no $lib: run the build stage first"
  local names exported all us="" missing=0 count=0 kind name objdump=objdump
  command -v objdump >/dev/null || objdump=llvm-objdump
  # The C++ names are Linux's and macOS's: simee's Windows loader looks up only the C API.
  names=$(sed -E '/^#|^$/d' "$here/exports.txt")
  [[ $os == windows ]] || names=$(sed -E '/^#|^$/d' "$here/exports.txt" "$here/symbols-$os.txt")
  names=$(tr -d '\r' <<<"$names")
  if [[ $os == windows ]]; then
    # objdump -p prints the export table: "[ ordinal] +base[ ordinal] rva name" (GNU, LLVM alike).
    exported=$($objdump -p "$lib" | tr -d '\r' | awk '/Export Table|\[Ordinal\/Name Pointer\]/ { on = 1 } on' | awk '{ print "0 T " $NF }')
    all=$exported
  elif [[ $os == linux ]]; then
    exported=$(nm -D --defined-only "$lib")
    all=$(nm --defined-only "$lib")
  else
    exported=$(nm -gU "$lib")
    all=$(nm -U "$lib")
    us=_
  fi
  while read -r kind name; do
    [[ -n $name ]] || { name=$kind && kind=exported; }
    count=$((count + 1))
    if [[ $kind == private ]]; then
      grep -qE " [Tt] $us$name\$" <<<"$all"
    else
      grep -qE " [TWVDS] $us$name\$" <<<"$exported"
    fi || {
      echo "gfxstream: missing $kind symbol $name" >&2
      missing=1
    }
  done <<<"$names"
  ((missing == 0)) || die "$lib lacks symbols simee loads"
  say "symbols: all $count names simee loads are present"

  if [[ $os == macos && $arch == arm64 ]]; then
    # simee reads the channel's size from createRenderChannel's first 24 instructions: the immediate
    # of a `mov w0` right before a call (macho::first_allocation_size). Without one, guests on the
    # GLES pipe get no channel.
    { otool -tV -p __ZN9gfxstream4host12RendererImpl19createRenderChannelEPNS_6StreamEj "$lib" || true; } |
      awk '/^[0-9a-f]+\t/ { if (++n > 24) exit; if (size && $2 == "bl") found = 1; size = /\tmov\t[wx]0, #0x/ } END { exit !found }' ||
      die "createRenderChannel's allocation size isn't where simee reads it"
  fi

  if [[ $os == windows ]]; then
    # Import table: only DLLs Windows itself ships (the UCRT included); the SDK's lib64 has no MinGW runtime.
    local bad
    bad=$($objdump -p "$lib" | tr -d '\r' | sed -n 's/^[[:space:]]*DLL Name: //p' | sort -u |
      grep -Eiv '^(kernel32|user32|gdi32|advapi32|shell32|shlwapi|ole32|oleaut32|ws2_32|ntdll|bcrypt|crypt32|version|winmm|dwmapi|setupapi|imm32|rpcrt4|userenv|psapi|iphlpapi|opengl32|d3d11|dxgi|msvcrt|ucrtbase|api-ms-win-[a-z0-9-]+)\.dll$' || true)
    [[ -z $bad ]] || die "imports DLLs Windows doesn't ship: $bad"
  elif [[ $os == linux ]]; then
    local dynamic needed
    dynamic=$(readelf -d "$lib")
    grep -q 'SONAME.*\[libgfxstream_backend\.so\.0\]' <<<"$dynamic" || die "unexpected SONAME"
    needed=$(sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' <<<"$dynamic" | grep -Ev '^(libstdc\+\+\.so\.6|libm\.so\.6|libgcc_s\.so\.1|libc\.so\.6|ld-linux-.*\.so\.[0-9]+|libpthread\.so\.0|libdl\.so\.2|librt\.so\.1)$' || true)
    [[ -z $needed ]] || die "links against libraries the SDK layout doesn't carry: $needed"
  else
    [[ $(otool -D "$lib" | tail -n 1) == @rpath/libgfxstream_backend.dylib ]] || die "unexpected install name"
    local bad
    bad=$(otool -L "$lib" | tail -n +3 | awk '{print $1}' | grep -Ev '^(/usr/lib/|/System/Library/)' || true)
    [[ -z $bad ]] || die "links against libraries outside the OS: $bad"
  fi
  (cd "$out" && if command -v sha256sum >/dev/null; then sha256sum --check --quiet SHA256SUMS; else shasum -a 256 -c --quiet SHA256SUMS; fi)
  say "verified $lib"
}

package() {
  [[ -f $out/SHA256SUMS ]] || die "nothing built in $out"
  local name=gfxstream-backend-$version-$os-$arch
  local dist=$work/dist
  mkdir -p "$dist"
  rm -rf "${dist:?}/$name"
  cp -R "$out" "$dist/$name"
  # Deterministic order and owners, so the tarball's bytes follow its contents.
  (cd "$dist" && find "$name" -print | LC_ALL=C sort >"$name.list" &&
    if grep -q GNU <<<"$(tar --version 2>/dev/null)"; then
      tar --owner=0 --group=0 --numeric-owner --mtime="@${SOURCE_DATE_EPOCH:-0}" --no-recursion -T "$name.list" -cf - | gzip -n >"$name.tar.gz"
    else
      tar --uid 0 --gid 0 --no-recursion -T "$name.list" -cf - | gzip -n >"$name.tar.gz"
    fi && rm -f "$name.list" && rm -rf "$name")
  echo "$(sha256_of "$dist/$name.tar.gz")  $name.tar.gz" >"$dist/$name.tar.gz.sha256"
  say "packaged $dist/$name.tar.gz"
  echo "$dist/$name.tar.gz"
}

case $stage in
  build) build ;;
  verify) verify ;;
  package) package ;;
  all)
    build
    verify
    package
    ;;
esac
