# simee's branch of gfxstream

This fork builds `libgfxstream_backend` for [simee](https://github.com/auto-mobile-oss/simee), the
Android emulator and iOS simulator toolkit. simee downloads the release assets through its
`emu-sdk` (auto-mobile-oss/simee#3098) instead of compiling gfxstream itself.

- `main` mirrors [google/gfxstream](https://github.com/google/gfxstream) (itself a mirror of AOSP's
  `platform/hardware/google/gfxstream`). Nothing is committed to it.
- `simee` is an upstream commit (`pins.env`'s `UPSTREAM_BASE`) plus this directory, the release
  workflow and a short patch series. Each patch is one commit naming its upstream change on
  android-review.googlesource.com, or why it isn't upstream. A patch upstream merges is dropped at
  the next merge of upstream.

lavapipe, the CPU Vulkan driver simee uses on Linux hosts without a GPU, is built in
[auto-mobile-oss/mesa](https://github.com/auto-mobile-oss/mesa/tree/simee). Its releases up to
`lavapipe-26.2.8-3` are here.

## Build

`simee/build.sh` builds, checks the exports simee loads (`exports.txt`, `symbols-<os>.txt`) and
packages `gfxstream-backend-<version>-<os>-<arch>.tar.gz` (`lib64/`, `LICENSE`, `BUILD-INFO.json`,
`SHA256SUMS`). Hosts: linux-x86_64, linux-arm64, macos-arm64, macos-x86_64, windows-x86_64 and
windows-arm64.

The workflow builds the three Linux/macOS-arm64 hosts on pull requests and pushes. The Intel macOS and
Windows hosts run only from `workflow_dispatch` or a `simee-*` tag, on GitHub-hosted runners (no
self-hosted runners), and also load the library and resolve every name in `exports.txt`.

macOS needs Xcode, ninja and pkg-config. The Intel build runs on GitHub's `macos-15-intel` runner
with the arm64 build's flags; `verify` skips the `createRenderChannel` instruction check there,
because simee reads that channel size from arm64 code only.

Windows builds in MSYS2's shell, as upstream's own Windows build does
(`.github/workflows/presubmit_meson.yaml`): GCC (UCRT64) on x86_64, and clang (CLANGARM64) on arm64,
where MSYS2 has no GCC. The DLL links `-static`, so it imports only DLLs Windows ships (`verify`
checks the import table) and the archive needs no MinGW runtime beside it. Meson names it
`libgfxstream_backend-0.dll`; the archive carries it as `lib64/libgfxstream_backend.dll`, the name
simee's loader opens (`BACKEND` in `crates/emu-gfxstream`). `verify` reads the export table for the
24 C names in `exports.txt`; the C++ names in `symbols-<os>.txt` are for Linux and macOS only. No
ThinLTO or export list here: the Windows DLL exports what upstream marks `VG_EXPORT`.

Windows source patches: `egl_os_api_wgl.cpp` includes `<vector>` itself (libc++ on arm64 doesn't pull
it in).

The Linux releases are built on Ubuntu 22.04, the oldest
glibc and libstdc++ they run on, with:

    apt-get install clang-15 lld-15 llvm-15 libstdc++-11-dev ninja-build pkg-config python3 curl \
      libdrm-dev libxcb1-dev libx11-dev

### Why ThinLTO on Linux

gfxstream unpacks each Vulkan command through many small functions in different files. ThinLTO
inlines across them, and exporting only the names simee looks up lets it drop the rest. Server CPU
time against the GCC 11 build of `simee-2026.12.12`, without the host driver's work and with two
processors for the server (`bench.py --placement two`):

| processor (runners) | all workloads | draw calls only |
|---|---|---|
| arm64, Neoverse N2 (1) | -6.6% | -14.3% |
| x86_64, AMD EPYC 7763 (2) | -5.3%, -3.4% | -13.1%, -8.3% |
| x86_64, Intel Xeon 6973P-C (1) | -2.8% | -1.1% |
| x86_64, Intel Xeon 6975P-C (2) | -1.9%, -1.8% | -1.1%, -1.5% |
| x86_64, Intel Xeon Platinum 8573C (1) | -1.3% | +0.4%, not distinguishable from zero |

With one of those two on the client's core (`--placement shared`) the runs scatter more: the medians
agree, but only one of the EPYCs is distinguishable from zero.

With lavapipe doing the work the average over the workloads is not distinguishable from zero on any
of them (a later run had -0.8% on a Neoverse V3). The file is about a quarter smaller on x86_64 and
a fifth on arm64, and loads in about half the time. The numbers come from GitHub's shared runners
and from `kumquat` with Mesa's guest driver, not from simee: an app gains the share of its time that
goes to decoding, and no more.

One case is worse. With all of the server's threads confined to a single hardware thread of an Intel
Xeon, small draws without the host driver's work took 24% to 206% more server CPU than with the GCC
build, which itself takes two to four times as much there as with two hardware threads on three of
the four runners. AMD and arm64 did not show it, nor did draws with lavapipe. The cause is not
known; the server's context switches do not increase with it. Don't confine simee's renderer to one
hardware thread.

Tried and left out:

- x86-64-v3: no gain over ThinLTO, and it needs AVX2.
- Profile-guided optimization, on top of ThinLTO: -2.4% on arm64 (Neoverse V3) and -5.5% on x86_64
  (EPYC 7763, the server on one hardware thread; Intel was not measured) without the host driver's
  work. With lavapipe nothing measurable on average, though creating objects (-3.9% on x86_64, -1.4%
  on arm64) and pipelines (-1.9% on x86_64) did gain. The profile has to be trained again as
  upstream changes.
- Hiding the exports alone (no gain) and GCC's LTO (-2.2% on arm64). These two come from an earlier
  and shorter run of 12 rounds, whose arm64 machine was a Neoverse N2 and whose x86_64 machine, a Xeon
  6975P-C, could not tell even ThinLTO from the release (-2.5% [-3.7, +0.9]).

`.github/workflows/simee-bench.yml`, run by hand, compares this branch with the last release; do it
at every sync with upstream. `bench/` holds what it runs. Which x86_64 processor a runner has is luck,
so it takes several; judge AMD and Intel apart.

## Release

Push a tag `simee-<yyyy>.<mm>.<dd>[.<n>]` on `simee`: `.github/workflows/simee-release.yml` builds
every target and publishes a GitHub release with the tarballs and a `SHA256SUMS`. A push to `simee`
builds the same artifacts without publishing.

Only the renderer library is built here. ANGLE, SwiftShader, the Vulkan loader and MoltenVK still
come from the Android SDK's `emulator` package, which simee overlays this library onto.
