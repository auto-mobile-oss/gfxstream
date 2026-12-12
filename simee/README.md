# simee's branch of gfxstream

This fork builds `libgfxstream_backend` for [simee](https://github.com/auto-mobile-oss/simee), the
Android emulator and iOS simulator toolkit. simee downloads the release assets through its
`emu-sdk` (auto-mobile-oss/simee#3098) instead of compiling gfxstream itself.

- `main` mirrors [google/gfxstream](https://github.com/google/gfxstream) (itself a mirror of AOSP's
  `platform/hardware/google/gfxstream`). Nothing is committed to it.
- `simee` is an upstream commit (`pins.env`'s `UPSTREAM_BASE`) plus this directory, the release
  workflow and a short patch series. Each patch is one commit naming its upstream change on
  android-review.googlesource.com, or why it isn't upstream. A patch upstream merges is dropped at
  the next rebase.

## Build

`simee/build.sh` builds, checks the exports simee loads (`exports.txt`, `symbols-<os>.txt`) and
packages `gfxstream-backend-<version>-<os>-<arch>.tar.gz` (`lib64/`, `LICENSE`, `BUILD-INFO.json`,
`SHA256SUMS`). Linux x86_64 and arm64, macOS arm64.

macOS needs Xcode, ninja and pkg-config. The Linux releases are built on Ubuntu 22.04, the oldest
glibc and libstdc++ they run on, with:

    apt-get install clang-15 lld-15 llvm-15 libstdc++-11-dev ninja-build pkg-config python3 curl \
      libdrm-dev libxcb1-dev libx11-dev

### Why ThinLTO on Linux

gfxstream unpacks each Vulkan command through many small functions in different files. ThinLTO
inlines across them, and exporting only the names simee looks up lets it drop the rest. Against the
GCC 11 build of `simee-2026.12.12`, server CPU time (95% interval; two runs of the same library
differed by up to 1%):

| | arm64, Neoverse V3 | x86_64, EPYC 7763 |
|---|---|---|
| host driver's work left out | -6.8% [-6.9, -6.5] | -5.4% [-5.7, -4.7] |
| the same, draw calls only | -16.4% [-16.5, -16.3] | -12.8% [-13.1, -12.4] |
| with lavapipe doing the work | -0.9% [-1.5, -0.5] | -1.4% [-1.9, +0.1] |

The file is about a quarter smaller on x86_64 and a fifth on arm64, and loads in about half the
time. The numbers come from GitHub's shared runners and from `kumquat` with Mesa's guest driver,
not from simee: an app gains the share of its time that goes to decoding, and no more.

Tried and left out:

- x86-64-v3: no gain over ThinLTO, and it needs AVX2.
- Profile-guided optimization, on top of ThinLTO: -2.4% on arm64 and -5.5% on x86_64 without the host
  driver's work. With lavapipe nothing measurable on average, though creating objects (-3.9% on
  x86_64, -1.4% on arm64) and pipelines (-1.9% on x86_64) did gain. The profile has to be trained
  again as upstream changes.
- Hiding the exports alone (no gain) and GCC's LTO (-2.2% on arm64). These two come from an earlier
  and shorter run of 12 rounds, whose arm64 machine was a Neoverse N2 and whose x86_64 machine, a Xeon
  6975P-C, could not tell even ThinLTO from the release (-2.5% [-3.7, +0.9]).

`.github/workflows/simee-bench.yml`, run by hand, compares this branch with the last release; do it
at every sync with upstream. `bench/` holds what it runs.

## Release

Push a tag `simee-<yyyy>.<mm>.<dd>[.<n>]` on `simee`: `.github/workflows/simee-release.yml` builds
every target and publishes a GitHub release with the tarballs and a `SHA256SUMS`. A push to `simee`
builds the same artifacts without publishing.

Only the renderer library is built here. ANGLE, SwiftShader, the Vulkan loader and MoltenVK still
come from the Android SDK's `emulator` package, which simee overlays this library onto.
