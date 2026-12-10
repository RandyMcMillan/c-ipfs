# Apple signing & notarization

The darwin leg of `.github/workflows/release.yml` signs and notarizes the
release binaries before packaging, so downloaded tarballs pass Gatekeeper.
It also builds a signed, notarized, **stapled** `.pkg` installer and a
signed, notarized, **stapled** `.dmg` disk image. The flow mirrors
disk-inventory-x `Release.sh`, adapted from an `.app` bundle to bare CLI
executables plus installer/image packaging.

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

## What is NOT Apple-signed/notarized: libipfs.a and WASM bundles

The `libipfs_<version>_<os>_<arch>.tar.gz` embed package is not Apple-signed.
A static archive is an `ar` container of object files, not a
linked Mach-O image — `codesign` rejects it and notarytool has nothing to
attach a ticket to. Signing happens at the CONSUMER's link step: embedders
link `libipfs.a` into their own binary and sign/notarize that result with
their own Developer ID, which covers the linked objects. Our integrity
story for the archive is the cosign signature below, the published
`.sha256`, and the release gate that extracts the tarball, links a minimal
consumer against it, and runs it.

The `cipfs-codec_<version>_wasm.tar.gz` bundle (`.wasm`, `.mjs`, `.d.ts`) is
likewise not an Apple binary; its integrity gate is the Helia differential
suite (`helia/wasm-codec-test.mjs`), the published `.sha256`, and cosign.

## Archive signatures (cosign keyless)

Every archive the release publishes — binary tarballs, libipfs embed
tarballs, the WASM codec bundle, the .pkg, the .dmg — carries a detached cosign signature (`X.sig`)
and certificate (`X.pem`) next to it on the release page. Keyless means
there is no repository secret and no long-lived key: the workflow mints a
GitHub OIDC token, Fulcio exchanges it for a short-lived certificate whose
identity IS the release workflow, and Rekor logs the signing event. The
Apple signatures above answer "is this binary trustworthy on macOS"; the
cosign signature answers "did this exact archive come from THIS repo's
release workflow" — the question a `.sha256` sitting next to its artifact
cannot answer.

Verify any asset:

```
cosign verify-blob \
  --certificate c-ipfs_0.2.2_darwin_arm64.tar.gz.pem \
  --signature c-ipfs_0.2.2_darwin_arm64.tar.gz.sig \
  --certificate-identity-regexp \
    'https://github.com/RandyMcMillan/c-ipfs/.github/workflows/release.yml@.*' \
  --certificate-oidc-issuer https://token.actions.githubusercontent.com \
  c-ipfs_0.2.2_darwin_arm64.tar.gz
```

The cosign binary itself is pinned (`COSIGN_VERSION` in release.yml) and
checksum-verified against the release's `cosign_checksums.txt` before use.

## Release announcements (nostr)

On a fully green release, the `announce` job posts to a public relay set,
all signed by the project release key — follow or verify announcements
from:

```
npub13y0grs8axxd983ffsnkqptrnvvtglazwy4shv5m6pr80fnrezp0spknhd5
```

Events per release:

- **kind 1** — the announcement note: version, asset checksums, cosign
  pointer, release link (tags `t=c-ipfs`, `t=release`, `t=ipfs`,
  `r=<repo url>`).
- **kind 30617** (NIP-34 repo announcement, `d=c-ipfs`) — name,
  description, web/clone URLs, relay list, root revision.
  Parameterized-replaceable, so each release refreshes the same event.
- **kind 30618** (NIP-34 repo state, `d=c-ipfs`) — `refs/heads/master`
  and `refs/tags/<tag>` commit SHAs plus the HEAD ref; how nostr git
  clients learn the release exists.

The secret half lives only in the `NOSTR_RELEASE_KEY` repo secret; the job
skips cleanly when it is unset. Relays default to
`wss://relay.damus.io wss://nos.lol wss://relay.nostr.band`, overridable
via the `NOSTR_RELAYS` repo variable.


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

5. For the `.pkg` installer leg, create a **Developer ID Installer**
   certificate at developer.apple.com → Certificates → + →
   "Developer ID Installer" (no services/capabilities attach to it —
   just upload a CSR from Keychain Access → Certificate Assistant →
   "Request a Certificate From a Certificate Authority", download the
   `.cer`, double-click to import). Then export it as a `.p12` the same
   way and load two more secrets:

```
gh secret set APPLE_INSTALLER_CERT_P12 -R RandyMcMillan/c-ipfs < <(base64 -i developer-id-installer.p12)
```

```
gh secret set APPLE_INSTALLER_CERT_PASSWORD -R RandyMcMillan/c-ipfs
```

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

```
gh variable set APPLE_INSTALLER_IDENTITY -R RandyMcMillan/c-ipfs
```

## Installer package (.pkg)

After the tarball is verified, the macOS leg builds a component package
from the same signed stage tree:

1. `pkgbuild --root stage --identifier com.randymcmillan.c-ipfs
   --install-location /usr/local --sign "Developer ID Installer: ..."`
   — installs `bin/c-ipfs`, `bin/c-ipfswatch`, and
   `lib/c-ipfs/libp2p.dylib` under `/usr/local`, which matches the
   binaries' `@loader_path/../lib/c-ipfs` rpath.
2. `xcrun notarytool submit dist/*.pkg --wait` — `.pkg` is a first-class
   notarization format.
3. `xcrun stapler staple` — unlike bare binaries, a `.pkg` carries its
   notarization ticket, so Gatekeeper validates it **offline**.
4. `spctl --assess --type install` — the correct spctl assessment type
   for packages (unlike `execute`, which only understands `.app`).
5. The `.sha256` is computed **after** stapling, because stapling
   rewrites the package.

The installer ships as `c-ipfs_<version>_darwin_arm64.pkg` on the GitHub
release next to the tarball. Verify a downloaded one with:

```
pkgutil --check-signature c-ipfs_0.1.55_darwin_arm64.pkg
```

```
spctl --assess --type install --verbose=4 c-ipfs_0.1.55_darwin_arm64.pkg
```

## Disk image (.dmg)

Also from the same signed stage tree:

1. `hdiutil create -volname "c-ipfs <version>" -srcfolder ... -format UDZO`
   — the image root carries `bin/`, `lib/`, LICENSE, README; the binaries'
   `@loader_path/../lib/c-ipfs` rpath resolves when run from the mounted
   image (keep `bin` and `lib` together if copying out).
2. `codesign --sign "Developer ID Application: ..." --timestamp` on the
   `.dmg` itself — dmg containers sign with the **Application** identity
   (the Installer cert is only for .pkg).
3. `xcrun notarytool submit --wait` — dmg is a first-class format.
4. `xcrun stapler staple` — the image carries its ticket: offline
   Gatekeeper validation.
5. `xcrun stapler validate` gates the result. (NOT `spctl --assess --type
   open` — that rejects dmgs with "Insufficient Context"; `open` is the
   document path. Same instrument-mismatch class as spctl-execute on bare
   binaries — run 47560417862.)

Verify a downloaded one with:

```
codesign --verify --verbose=2 c-ipfs_0.1.55_darwin_arm64.dmg
```

```
xcrun stapler validate c-ipfs_0.1.55_darwin_arm64.dmg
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
- **"Apple could not verify c-ipfs is free of malware" on a
  browser-downloaded tarball** — the binary IS signed + notarized, but
  Gatekeeper checks the ticket online on FIRST RUN of a quarantined file;
  if that first run happens before Apple's ticket propagates (observed:
  ~30 min after acceptance on 2026-12-05), the denial is CACHED against
  the file and the block persists even after the ticket is live. Fixes,
  any of:

```
sudo pkill syspolicyd
```

  (clears the assessment cache), or copy the binary to a fresh name and
  run that (new file → new assessment), or System Settings → Privacy &
  Security → "Open Anyway". Two structural avoidances: `curl`/`wget`
  downloads never get the quarantine xattr (no prompt at all), and the
  .pkg/.dmg installers sidestep it entirely (pkg-installed files carry no
  quarantine; the dmg is stapled with its ticket).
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
