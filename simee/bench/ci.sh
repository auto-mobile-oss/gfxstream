#!/usr/bin/env bash
# The steps the jobs of simee-bench.yml share, on GitHub's Ubuntu runners.
#
#   simee/bench/ci.sh deps             what building the library needs, on Ubuntu 22.04
#   simee/bench/ci.sh build NAME       build GFX_ARM twice into $RUNNER_TEMP/build-{1,2}, compare, describe
#   simee/bench/ci.sh runtime [STACK]  what running the stack needs, on Ubuntu 24.04; unpacks STACK
set -euo pipefail

case ${1:-} in
  deps)
    sudo apt-get update -q
    # LLVM 15 is the newest in Ubuntu 22.04's own archive; its instrumentation runtime is in
    # libclang-common.
    sudo apt-get install -y --no-install-recommends \
      build-essential ninja-build pkg-config python3 curl libdrm-dev libxcb1-dev libx11-dev \
      clang-15 lld-15 llvm-15 libclang-common-15-dev
    ;;

  build)
    name=${2:?usage: ci.sh build NAME}
    for n in 1 2; do
      simee/build.sh --work "$RUNNER_TEMP/build-$n" --version bench build 2>&1 | tee "build-$n.log"
      simee/build.sh --work "$RUNNER_TEMP/build-$n" --version bench verify
    done
    cmp "$RUNNER_TEMP"/build-{1,2}/out/lib64/libgfxstream_backend.so
    cat "$RUNNER_TEMP/build-1/out/BUILD-INFO.json"
    lib=$RUNNER_TEMP/build-1/out/lib64/libgfxstream_backend.so
    versions=$(objdump -T "$lib")
    newest() { grep -o "$1_[0-9.]*" <<<"$versions" | sort -uV | tail -n 1; }
    {
      echo "### $name"
      echo
      echo "| file bytes | text bytes | exported | newest glibc | newest libstdc++ | needs |"
      echo "|---|---|---|---|---|---|"
      echo "| $(stat -c %s "$lib") | $(size -A "$lib" | awk '$1 == ".text" { print $2 }')" \
        "| $(nm -D --defined-only "$lib" | wc -l) | $(newest GLIBC) | $(newest GLIBCXX)" \
        "| $(readelf -d "$lib" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | paste -sd' ') |"
      echo
      if [[ $GFX_ARM == pgo ]]; then
        echo "Functions the profile no longer matches: $(grep -ci 'hash mismatch' build-1.log || true)" \
          "of $(llvm-profdata-15 show "$GFX_PROFILE" | sed -n 's/^Total functions: //p')"
        echo
      fi
    } | tee -a "$GITHUB_STEP_SUMMARY"
    ;;

  runtime)
    sudo apt-get update -q
    sudo apt-get install -y --no-install-recommends \
      libc6 libc6-dbg libdrm2 libegl1 libvulkan-dev mesa-vulkan-drivers llvm-15 xz-utils binutils
    sudo apt-get install -y --no-install-recommends "linux-tools-$(uname -r)" || echo "no perf for this kernel"
    sudo sysctl -w kernel.perf_event_paranoid=-1 kernel.kptr_restrict=0
    # The server looks for the library by its SONAME.
    for dir in libs/*/lib64; do ln -s libgfxstream_backend.so "$dir/libgfxstream_backend.so.0"; done
    [[ -z ${2:-} ]] || tar -xf "$2" -C "$RUNNER_TEMP"
    lscpu --extended
    lscpu | grep -E 'Model name|Thread|Core|L[23]'
    dpkg-query -W mesa-vulkan-drivers libvulkan1 libc6
    ;;

  *)
    echo "usage: ci.sh deps | build NAME | runtime [STACK]" >&2
    exit 2
    ;;
esac
