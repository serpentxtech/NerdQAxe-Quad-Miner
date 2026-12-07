# Releasing

Checklist for cutting a NerdQAxe Quad Miner release. Two steps here have each
already shipped broken once, so they are called out explicitly.

## 1. Build

```bash
BOARD=NERDQAXEPLUS2 idf.py fullclean && BOARD=NERDQAXEPLUS2 idf.py build
./merge_bin.sh nerdqaxe-quad-miner-factory-<tag>.bin
```

Use `fullclean` and pass `BOARD` explicitly. `BOARD` is a compile definition, so
an incremental build silently reuses whatever board the CMake cache was last
configured for — you can ship a binary for the wrong hardware without any error.
Confirm `-- Selected board: NERDQAXEPLUS2` appears in the output.

Bump `firmware/version.txt` in the same change as the code. Shipping different
binaries under one version string makes field reports impossible to interpret.

## 2. Verify on hardware before publishing

Flash a real device and check it mines, all pools reconnect, and the log
websocket still streams. A build that compiles is not a build that works.

## 3. Publish the GitLab release — this is NOT optional

Pushing code, binaries and `docs/manifest.json` does **not** update the device's
**Settings → Release & Update** panel. That panel reads the **GitLab Releases
API**, so until a release exists it keeps offering the previous version — and
will happily "update" a user *backwards*.

```bash
glab release create <tag> <assets...> --repo decentralized-mining/NerdQAxe-Quad-Miner \
  --ref <full-40-char-sha> --name "..." --notes-file notes.md
```

**`esp-miner-NerdQAxe++.bin` cannot be attached that way.** GitLab rejects `+`
in a release link's filepath (`400 Links filepath is in an invalid format`), and
the filename cannot be changed because the device validates it against its own
`deviceModel`. Upload that one file to the package registry and attach it as a
link with no `filepath`:

```bash
glab api --method PUT --input esp-miner-NerdQAxe++.bin \
  "projects/89926810/packages/generic/firmware/<ver>/esp-miner-NerdQAxe%2B%2B.bin"
glab api --method POST "projects/89926810/releases/<tag>/assets/links" \
  -f name="esp-miner-NerdQAxe++.bin" \
  -f url="https://gitlab.com/api/v4/projects/89926810/packages/generic/firmware/<ver>/esp-miner-NerdQAxe++.bin"
```

### Required assets — both naming schemes

The firmware validates upload filenames exactly, so a release needs the
tag-suffixed names *and* the plain names the manual-update path expects:

| Asset | Why |
|---|---|
| `nerdqaxe-quad-miner-factory-<tag>.bin` | **Install from GitHub.** Must match `buildFactoryNameFor()` in `settings.component.ts` or the panel will not offer the release at all. |
| `esp-miner-<tag>.bin` | Provenance / manual download |
| `www-<tag>.bin` | Provenance / manual download |
| `esp-miner-NerdQAxe++.bin` | **Manual Update → Firmware.** Must equal `esp-miner-<deviceModel>.bin` or the UI rejects the file by name. |
| `www.bin` | **Manual Update → Website.** Must be exactly `www.bin`. |
| `SHA256SUMS` | Checksums for every asset above, so a download can be verified. Generated **last**, over the exact files being uploaded. |

Omitting the two plain names forces every user to rename files by hand before
they can update.

### SHA256SUMS

Generate it over the finished assets in `sha256sum --binary` format, so that a
user who downloads them into one directory can run `sha256sum -c SHA256SUMS`:

```bash
cd <staging-dir>
sha256sum -b *.bin | sort -k2 > SHA256SUMS
```

Then upload and link it like any other asset. Three things matter:

- **Generate it last, from the files you are about to upload.** A sums file
  built from an earlier build is worse than no sums file, because it looks
  authoritative and will fail verification for an image that is actually fine.
- **It goes in the package registry**, not the project upload area, which is
  writable by any signed-in user — see section 5.
- **`StayOpen-Miner-Firmware` uses the same format**, so one `sha256sum -c`
  habit works across the group.

Note the name column will read `*esp-miner-NerdQAxe++.bin` with the literal
`+` characters. That is only a problem in the registry **PUT path**, where `+`
has to be `%2B`; inside the sums file it stays literal.

The pages job reads this asset and verifies the factory image against it before
building the site, so a corrupted or swapped upload cannot reach the flasher. It
is optional there: a release without `SHA256SUMS` logs that it is skipping the
check, which is what keeps v0.1.11 and earlier building.

## 4. Refresh the web flasher

The flasher at <https://decentralized-mining.gitlab.io/NerdQAxe-Quad-Miner/>
serves the factory image the **newest release** links, fetched from the package
registry by the `pages` job at build time. Nothing is committed per release, and
the job rewrites the manifest's `version` to the release tag, so the page can
never claim a version it is not serving. (`docs/manifest.json` carries
`"version": "unreleased"` in the tree for that reason -- only the built site
names a real one.)

It does mean the site is a pipeline behind. Publishing a release does not start
one, and the version bump commit's pipeline ran *before* the release existed, so
it picked up the previous release. Trigger a pipeline once the release is up:

```bash
glab api --method POST "projects/89926810/pipeline" -f ref=main
```

The job picks the single asset whose name contains `factory` and refuses any
link outside
`https://gitlab.com/api/v4/projects/89926810/packages/generic/firmware/`, for
the same reason the device-side allowlist does: Pages would be serving a
stranger's upload from our own origin. It also checks that image against the
release's `SHA256SUMS` when one is published. A release with no factory image, or one
linked from elsewhere, fails the job rather than publishing a stale or untrusted
site, and the previous deploy stays up.

The manifest flashes one part at offset 0 rather than the five it used to name.
The factory image is a full-flash image -- bootloader at 0, partition table at
0x8000 (byte-identical to the one the old manifest shipped), app at 0x10000,
`www` at 0x410000, `ota_data` at 0xf10000 -- so one part covers all of it, and
`docs/firmware/` is gone.

## 5. The OTA allowlist is pinned to this project

`ALLOWED_FW_URL_PREFIXES` in `main/http_server/handler_ota_factory.cpp`
allowlists which URLs **Install from release** will flash. It is a security
control — the endpoint takes a URL from the client and flashes whatever it finds
there.

It holds a single prefix, pinned to the **numeric project id**, so that
renaming or transferring the project cannot break it and no other project can
be used as a firmware source. The project upload area is deliberately excluded;
see below for why. It has to agree with `baseReleasesUrl` in
`github-update.service.ts`. This once shipped pointing at upstream while the
frontend already pointed here, and every Install-from-release failed with
`400 Invalid or unsafe URL` until v0.1.5 — change both halves in one commit.

**Every asset must be published to the generic package registry.** That is the
only place the device trusts:

    https://gitlab.com/api/v4/projects/<id>/packages/generic/firmware/<ver>/<file>

Attaching a file with `glab release create <tag> file.bin` is *not* enough. That
puts it in the project upload area and links it as
`https://gitlab.com/-/project/<id>/uploads/<hash>/<file>`, which the device
refuses with `400 Invalid or unsafe URL`.

**This is deliberate, not an oversight.** The upload area is writable by anyone:
on a public project with issues enabled, any signed-in user can attach a file
via `POST /projects/:id/uploads` and it is served from that same
`/-/project/<id>/uploads/` path, fetchable anonymously. Allowlisting that prefix
would accept a stranger's upload as a firmware source. The package registry
needs at least the Developer role.

So each asset is uploaded and then linked:

```bash
glab api --method PUT --input <file> \
  "projects/<id>/packages/generic/firmware/<ver>/<url-encoded-file>"
glab api --method POST "projects/<id>/releases/<tag>/assets/links" \
  -f name="<file>" -f url="https://gitlab.com/api/v4/projects/<id>/packages/generic/firmware/<ver>/<file>"
```

Percent-encode the filename in the PUT path (`+` becomes `%2B`), but leave it
literal in the link URL. The frontend hands the device the link's `url`, never
its `direct_asset_url`.
