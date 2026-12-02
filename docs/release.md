# Releasing ImCode

A `v*` tag runs `.github/workflows/release.yml`. It builds the Linux cores (x86_64, aarch64), the macOS app (signed, notarized, with the Linux cores inside), Linux AppImages (x86_64, aarch64) and Windows zips (x64, arm64), then makes one draft release with a `SHA256SUMS`. Check the draft and publish it by hand.

The core alone is attached too, for another app to ship (DearSQL downloads a pinned one and checks its hash): `imcode-core-linux-x86_64`, `imcode-core-linux-aarch64`, `imcode-core-macos-arm64` (ad hoc signed; the app re-signs it) and `imcode-core-windows-{x64,arm64}.zip` (the exe with its DLLs). Windows arm64 is new: its failure does not hold back the release yet.

The draft is made once Linux and Windows pass. Without the signing secrets below the macOS job builds only the core (`imcode-core-macos-arm64`, ad hoc signed), never an unsigned app; with them it also builds, signs and notarizes the app.

## macOS signing secrets

Set them under the repo's **Settings → Secrets and variables → Actions → New repository secret**, or with `gh secret set <NAME> -R dunkbing/imcode`. They can be the same certificate and key DearSQL uses; GitHub never shows a saved secret, so take them from the originals.

| Secret | What it is | How to get it |
|---|---|---|
| `MACOS_CERTIFICATE` | the **Developer ID Application** certificate with its private key, as a `.p12`, base64 | Keychain Access → My Certificates → right-click "Developer ID Application: …" → Export → `.p12` with a password. Then `base64 -i cert.p12 \| gh secret set MACOS_CERTIFICATE -R dunkbing/imcode` |
| `MACOS_CERTIFICATE_PASSWORD` | the password you gave that export | `gh secret set MACOS_CERTIFICATE_PASSWORD -R dunkbing/imcode` (it prompts) |
| `NOTARY_KEY` | an App Store Connect API key (`AuthKey_XXXX.p8`), base64 | App Store Connect → Users and Access → Integrations → App Store Connect API → Team Keys → generate one with the Developer role (the `.p8` downloads once). `base64 -i AuthKey_XXXX.p8 \| gh secret set NOTARY_KEY -R dunkbing/imcode` |
| `NOTARY_KEY_ID` | that key's ID (the `XXXX` in the file name) | shown in the keys table |
| `NOTARY_ISSUER` | the Issuer ID (a UUID) | shown above the keys table |

Check: `gh secret list -R dunkbing/imcode` lists all five. Delete the exported `.p12` afterwards.

### Adding macOS to a release that is already out as a draft

Once the secrets are set, re-run the failed jobs of the tag's run; the macOS job builds and the release job adds its zip to the same draft:

```sh
gh run list -R dunkbing/imcode --workflow release.yml --limit 3   # the tag's run id
gh run rerun <run-id> --failed -R dunkbing/imcode
```

## Auto-update (optional)

Without these repo **variables** the apps run but don't update themselves: `IMCODE_APPCAST_URL` and `IMCODE_UPDATE_KEY` (macOS and Windows: a Sparkle appcast and its ed25519 public key), `IMCODE_MANIFEST_URL` (the Linux AppImage's JSON manifest). See imshell's `docs/auto-update.md`. The Windows zip has no installer, so it never updates itself.
