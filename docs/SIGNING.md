# Apple signing & notarization

The darwin leg of `.github/workflows/release.yml` signs and notarizes the
release binaries before packaging, so downloaded tarballs pass Gatekeeper.
The flow mirrors disk-inventory-x `Release.sh`, adapted from an `.app`
bundle to bare CLI executables.

What gets signed, in order (innermost first):

1. `lib/c-ipfs/*.dylib`
2. `bin/c-ipfs`
3. `bin/c-ipfswatch` (hardlink of `c-ipfs`; signing by path covers both
   the shared-inode and split-inode cases)

Each with `--options runtime` (hardened runtime) and `--timestamp`
(secure timestamp, required for notarization).

Bare executables cannot be stapled — `xcrun stapler` only works on
`.app` / `.dmg` / `.pkg`. Gatekeeper instead validates notarized CLI
binaries online against the ticket registered by the notary submission.
Binaries fetched with `curl` never get a quarantine attribute anyway;
notarization matters for browser downloads and other quarantined paths.

## One-time credential setup

The Developer ID Application certificate already lives in the login
keychain of the build machine (DeepSpaceMBPro). To provision CI:

1. Export the certificate as a .p12:

   Keychain Access → My Certificates →
   "Developer ID Application: Randy McMillan (M684FYCYG6)" →
   right-click → Export → `.p12`, set an export password.

2. Create an app-specific password at appleid.apple.com →
   Sign-In and Security → App-Specific Passwords (for
   `randymcmillan1@mac.com`).

3. Load the three repo secrets:

```
gh secret set APPLE_CERT_P12 -R RandyMcMillan/c-ipfs < <(base64 -i developer-id.p12)
```

```
gh secret set APPLE_CERT_PASSWORD -R RandyMcMillan/c-ipfs
```

```
gh secret set APPLE_APP_SPECIFIC_PASSWORD -R RandyMcMillan/c-ipfs
```

4. Delete the local `.p12` copy once the secrets are set.

Optional overrides (the workflow bakes in Randy's values as defaults):

```
gh variable set APPLE_SIGNING_IDENTITY -R RandyMcMillan/c-ipfs
```

```
gh variable set APPLE_ID -R RandyMcMillan/c-ipfs
```

```
gh variable set APPLE_TEAM_ID -R RandyMcMillan/c-ipfs
```

## How the workflow uses them

Three macOS-only steps run between `make install` staging and tarball
packaging:

1. **Import Developer ID certificate** — creates a throwaway keychain
   (`cipfs-signing.keychain`, random password), imports the .p12, and
   runs `security set-key-partition-list -S apple-tool:,apple:,codesign:`
   so `codesign` can use the private key without a UI prompt. Missing
   that last command is the classic cause of CI hanging on a keychain
   dialog.
2. **Sign binaries** — signs dylibs then executables, then
   `codesign --verify --deep --strict` on both binaries.
3. **Notarize binaries** — `ditto -c -k --keepParent stage` into a zip,
   then `xcrun notarytool submit --wait`. A rejected submission fails
   the step; fetch the reason with:

```
xcrun notarytool log <submission-id> --apple-id randymcmillan1@mac.com --team-id M684FYCYG6 --password "$APPLE_APP_SPECIFIC_PASSWORD"
```

The packaged-tarball verify gate then extracts the tarball and hard-fails
the release unless every binary has the install rpath, a valid codesign
signature, a Developer ID authority, the hardened-runtime flag, and a
secure timestamp. (`spctl --assess` cannot gate this: it rejects bare
executables that are not inside an `.app` bundle, even when properly
signed and notarized.) An unsigned darwin build cannot be published.

## Testing the pipeline without cutting a release

Dispatch against an existing tag — the workflow file comes from master,
the build checks out the tag, and assets are clobbered onto the existing
release:

```
gh workflow run release.yml -R RandyMcMillan/c-ipfs -f tag=v0.1.55
```

## Verifying a downloaded artifact

```
tar -xzf c-ipfs_0.1.55_darwin_arm64.tar.gz
```

```
codesign --verify --deep --strict --verbose=2 c-ipfs_0.1.55_darwin_arm64/bin/c-ipfs
```

```
codesign -dv --verbose=4 c-ipfs_0.1.55_darwin_arm64/bin/c-ipfs 2>&1 | grep -E 'Authority=|Timestamp=|flags='
```

Expected: an `Authority=Developer ID Application: ...` line, a
`Timestamp=` line (secure timestamp), and `flags=0x10000(runtime)`
(hardened runtime).

Do NOT use `spctl --assess --type execute` on these binaries: it reports
`rejected (the code is valid but does not seem to be an app)` for every
bare executable, notarized or not — spctl's execute assessment is
app-bundle oriented.

## Troubleshooting

- **`dyld: Library not loaded: @rpath/libp2p.dylib ... code signature ...
  not valid for use in process: library load disallowed by system policy`**
  — the dylib carried a broken/ad-hoc signature. Proper Developer ID
  signing of every Mach-O in the tarball is the fix; this is exactly what
  the pipeline now guarantees.
- **`Killed: 9` on launch** — invalid signature on the main executable
  (e.g. the binary was modified after signing, or a hardlink was made
  before a post-signing rewrite). Sign after all rpath fixups and
  hardlinking; the Makefile's `install` target already orders this.
- **CI hangs at the sign step** — the keychain partition list is missing;
  see step 1 above.
- **`spctl --assess --type execute` says `rejected (the code is valid but
  does not seem to be an app)`** — expected for every bare executable,
  notarized or not; spctl's execute assessment is app-bundle oriented.
  Use `codesign --verify` plus the signature-property assertions above
  instead. (This false gate failed release run 47542925355.)
- **Gatekeeper still warns on a downloaded binary** — confirm the notary
  submission succeeded and covered the zip that contained that exact
  binary; check the notary log (command above).
- **Timestamp failures** — `--timestamp` needs network access to Apple's
  timestamp server; transient outages are retried by re-running the job.

## Local manual signing (reference)

If a local staged tree ever needs signing by hand, the incantation is:

```
codesign --force --sign "Developer ID Application: Randy McMillan (M684FYCYG6)" --options runtime --timestamp stage/lib/c-ipfs/libp2p.dylib
```

```
codesign --force --sign "Developer ID Application: Randy McMillan (M684FYCYG6)" --options runtime --timestamp stage/bin/c-ipfs
```

```
codesign --force --sign "Developer ID Application: Randy McMillan (M684FYCYG6)" --options runtime --timestamp stage/bin/c-ipfswatch
```

```
ditto -c -k --keepParent stage /tmp/c-ipfs-notarize.zip
```

```
xcrun notarytool submit /tmp/c-ipfs-notarize.zip --apple-id randymcmillan1@mac.com --team-id M684FYCYG6 --password "$APPLE_APP_SPECIFIC_PASSWORD" --wait
```

See also disk-inventory-x `Release.sh` / `RELEASE.md` for the original
`.app`-bundle version of this flow (that one can staple, since stapler
accepts `.app`).
