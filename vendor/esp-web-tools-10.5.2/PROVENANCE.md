# esp-web-tools 10.5.2 (vendored)

The browser-side flasher used by `../../index.html`. It is the code that talks to
the miner over Web Serial and writes the firmware, so it is served from this site
and pinned in this repository instead of loaded from a CDN: what it does changes
only when a commit changes it.

- Upstream: https://github.com/esphome/esp-web-tools (ESPHome / Open Home Foundation)
- License: Apache-2.0, see `LICENSE` in this directory (unmodified)
- Source: npm `esp-web-tools@10.5.2`, files from `package/dist/web/`, unmodified
- Tarball: https://registry.npmjs.org/esp-web-tools/-/esp-web-tools-10.5.2.tgz
- Tarball integrity (npm): `sha512-i5qsHv1bnrb/9gmKEN7qIaDTMOMy6OctrgFVXStrU2s79erY2Z7IKydveNk0eDhQTarfwyR4eXspOUIF6kYawg==`

`install-button.js` is byte-identical to what `https://unpkg.com/esp-web-tools@10.5.2/dist/web/install-button.js`
served when this was vendored. Every import in these files is relative (`./...`),
so nothing is fetched from anywhere else at run time.

`SHA256SUMS` lists every file here, and the pages job checks it before publishing,
so a hand edit that does not also update the sums fails the pipeline.

## Updating

1. Fetch `https://registry.npmjs.org/esp-web-tools/<version>` and note `dist.tarball`
   and `dist.integrity`.
2. Download the tarball, check its sha512 against `dist.integrity`, extract it.
3. Replace this directory with a new `esp-web-tools-<version>/` holding
   `package/dist/web/*.js` and `package/LICENSE`, regenerate `SHA256SUMS` from
   those files, and update this note.
4. Point the `<script>` in `docs/index.html` at the new directory.
5. Test a real flash before relying on it.
