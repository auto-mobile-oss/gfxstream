#!/usr/bin/env bash
# Build gfxstream's host renderer (libgfxstream_backend) from this checkout for simee, package it,
# and check it exports what simee's loader (crates/emu-gfxstream in auto-mobile-oss/simee) looks up.
#
#   simee/build.sh [--work DIR] [--jobs N] [--version V] [all|build|verify|package]
#
#   all      build, verify, then package (the default)
#   build    configure and compile in DIR/build, stage DIR/out/lib64
#   verify   the exports in exports.txt and symbols-<os>.txt, the library's install name or SONAME,
#            and that it links nothing the SDK's lib64 layout lacks
#   package  DIR/dist/gfxstream-backend-<V>-<os>-<arch>.tar.gz and its .sha256
#
# Linux (x86_64, arm64) and macOS (arm64). DIR defaults to ./out-simee. V defaults to
# `git describe`. SOURCE_DATE_EPOCH and -ffile-prefix-map keep the build directory out of the
# objects, so two builds of the same commit with the same compiler give the same bytes on Linux.
#
# Needs: git, python3, curl, a C++17 compiler, ninja and pkg-config; on Linux also the development
# packages for libdrm, libxcb and libx11. Meson is the hash-pinned wheel in pins.env. The Vulkan
# loader, ANGLE and the ICDs are opened at run time, not linked.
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
  Darwin) os=macos lib_name=libgfxstream_backend.dylib built=host/libgfxstream_backend.0.1.2.dylib ;;
  *) die "Linux and macOS only (Windows: not yet)" ;;
esac
case "$(uname -m)" in
  x86_64 | amd64) arch=x86_64 ;;
  aarch64 | arm64) arch=arm64 ;;
  *) die "unsupported machine $(uname -m)" ;;
esac
[[ $os == macos && $arch != arm64 ]] && die "macOS builds are arm64 only"
lib=$out/lib64/$lib_name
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
    python3 -I -c 'import sys, zipfile; zipfile.ZipFile(sys.argv[1]).extractall(sys.argv[2])' "$wheel" "$work/meson"
  fi
}

build() {
  meson_ready
  export PYTHONPATH=$work/meson
  meson() { python3 -m mesonbuild.mesonmain "$@"; }
  command -v ninja >/dev/null || die "ninja is not installed"
  command -v pkg-config >/dev/null || die "pkg-config is not installed"
  if [[ $os == linux ]]; then
    for mod in libdrm xcb x11; do
      pkg-config --exists "$mod" || die "pkg-config can't find $mod: install its development package"
    done
  fi

  local prefix="-ffile-prefix-map=$src=. -ffile-prefix-map=$work=."
  local link=
  if [[ $os == linux ]]; then
    link=-Wl,--build-id=sha1
  else
    export MACOSX_DEPLOYMENT_TARGET=${MACOSX_DEPLOYMENT_TARGET:-$MACOS_MIN}
  fi
  # Decoders: `auto` is GLES, Vulkan and the composer; `vulkan` alone doesn't compile at simee's
  # first pin (frame_buffer.h includes the GLES compat header).
  local setup=(setup "$work/build" "$src"
    -Dbuildtype=release -Db_ndebug=true -Ddefault_library=shared
    -Dgfxstream-build=host -Ddecoders=auto -Dlog-level=error
    "-Dcpp_args=$prefix" "-Dc_args=$prefix")
  [[ $os == macos ]] && setup+=("-Dobjc_args=$prefix" "-Dobjcpp_args=$prefix")
  [[ -n $link ]] && setup+=("-Dcpp_link_args=$link")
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
  if [[ $os == linux ]]; then cc=$(c++ --version | head -n 1); else cc=$(clang++ --version | head -n 1); fi
  python3 -I - "$out/BUILD-INFO.json" <<EOF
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
  "options": "buildtype=release decoders=auto log-level=error",
  "macos_min": "${MACOSX_DEPLOYMENT_TARGET:-}",
}, open(sys.argv[1], "w"), indent=2)
EOF
  (cd "$out" && for f in lib64/$lib_name LICENSE BUILD-INFO.json; do echo "$(sha256_of "$f")  $f"; done >SHA256SUMS)
  say "built $lib ($(wc -c <"$lib" | tr -d ' ') bytes, sha256 $(sha256_of "$lib"))"
}

# Exported as text (T) or weak (W) symbols. nm on macOS prefixes each with `_`.
verify() {
  [[ -f $lib ]] || die "no $lib: run the build stage first"
  local defined us="" missing=0 s
  if [[ $os == linux ]]; then
    defined=$(nm -D --defined-only "$lib")
  else
    defined=$(nm -gU "$lib")
    us=_
  fi
  local names
  names=$(grep -hv '^#' "$here/exports.txt" "$here/symbols-$os.txt")
  for s in $names; do
    grep -qE " [TW] $us$s\$" <<<"$defined" || {
      echo "gfxstream: missing export $s" >&2
      missing=1
    }
  done
  ((missing == 0)) || die "$lib lacks exports simee loads"
  say "exports: all $(wc -w <<<"$names" | tr -d ' ') names simee loads are present"

  if [[ $os == linux ]]; then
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
