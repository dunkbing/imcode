# Releasing ImCode

A `v*` tag runs `.github/workflows/release.yml`. It builds the Linux cores (x86_64, aarch64), Linux AppImages (x86_64, aarch64) and Windows zips (x64, arm64), then makes one draft release with a `SHA256SUMS`. The macOS app is not built in CI: CI has no signing keys, so it is built on a Mac (below). Check the draft and publish it by hand.

The core alone is attached too, for another app to ship (it downloads a pinned one and checks its hash): `imcode-core-linux-x86_64`, `imcode-core-linux-aarch64` and `imcode-core-windows-{x64,arm64}.zip` (the exe with its DLLs). Windows arm64 is new: its failure does not hold back the release yet.

## Steps

1. Tag `main` and push the tag: `git tag vX.Y.Z && git push origin vX.Y.Z`.
2. On a Mac, with `main` checked out at the tag and no local edits, run `scripts/release-mac vX.Y.Z` yourself in a terminal (notarytool reads its profile from the keychain, which an unattended or locked session can't). It downloads the tag's Linux cores from its CI run as soon as those two jobs pass (no need to wait for the draft), builds `ImCode.app`, signs and notarizes it, then makes `build-release/ImCode-macos-arm64.dmg`, notarized and stapled, beside the updater's `imcode-macos-arm64.zip`.
3. Upload both to the draft and add their lines to its `SHA256SUMS`: `gh release upload vX.Y.Z build-release/ImCode-macos-arm64.dmg build-release/imcode-macos-arm64.zip`, then download `SHA256SUMS`, append `shasum -a 256` of the two, and upload it with `--clobber`.
4. Check the draft and publish it.

## What the Mac needs

- The **Developer ID Application** identity in the login keychain (the one DearSQL signs with). Check with `security find-identity -v -p codesigning`.
- A notarytool keychain profile, `notarytool-dearsql` by default (DearSQL's; `IMSHELL_NOTARY_PROFILE` picks another). Make one once with `xcrun notarytool store-credentials <name> --apple-id <id> --team-id <team>` and an app-specific password.
- vcpkg at `~/vcpkg`, or `VCPKG_ROOT` set; `gh` signed in.

With no tag, `scripts/release-mac` makes a signed local build from the cores already in `build-core-linux/` and uploads nothing.

## Auto-update (optional)

Without these the apps run but don't update themselves: `IMCODE_APPCAST_URL` and `IMCODE_UPDATE_KEY` (macOS and Windows: a Sparkle appcast and its ed25519 public key; repo variables for Windows, environment variables for `scripts/release-mac`), `IMCODE_MANIFEST_URL` (the Linux AppImage's JSON manifest, a repo variable). See imshell's `docs/auto-update.md`. The Windows zip has no installer, so it never updates itself.
