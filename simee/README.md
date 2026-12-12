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

## Release

Push a tag `simee-<yyyy>.<mm>.<dd>[.<n>]` on `simee`: `.github/workflows/simee-release.yml` builds
every target and publishes a GitHub release with the tarballs and a `SHA256SUMS`. A push to `simee`
builds the same artifacts without publishing.

Only the renderer library is built here. ANGLE, SwiftShader, the Vulkan loader and MoltenVK still
come from the Android SDK's `emulator` package, which simee overlays this library onto.
