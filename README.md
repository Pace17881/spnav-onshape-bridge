# spnav-onshape-bridge

![build](https://github.com/Pace17881/spnav-onshape-bridge/actions/workflows/build.yml/badge.svg)
![packaging](https://github.com/Pace17881/spnav-onshape-bridge/actions/workflows/packaging.yml/badge.svg)

A small, self-contained C daemon that lets [Onshape](https://www.onshape.com/)
(and any other web app using the same 3Dconnexion browser API) use a
[spacenavd](https://github.com/FreeSpacenav/spacenavd)-driven 3D mouse on
Linux, in both Chromium and Firefox.

*Not affiliated with, endorsed by, or supported by Onshape, PTC, or
3Dconnexion. "Onshape" and "3Dconnexion" are trademarks of their respective
owners; this project interoperates with their published client-side behavior
the same way a browser extension or userscript does, without redistributing
any of their code.*

The current bridge has been tested interactively with Onshape in Chromium
153 and Firefox 155. It accepts the large command-icon messages that caused
the earlier reconnect loop. Motion sensitivity defaults to 0.35 and is
adjustable with `--sensitivity`. See [BROWSER_TEST.md](BROWSER_TEST.md) for
the test results and remaining limitations.

## Why this exists instead of using spacenav-ws

Onshape's browser client only talks to a local, proprietary WebSocket API
provided by 3Dconnexion's Windows driver - there's no Linux equivalent from
3Dconnexion, and spacenavd doesn't implement this protocol (see
[spacenavd#30](https://github.com/FreeSpacenav/spacenavd/issues/30)). The
existing community solution, [spacenav-ws](https://github.com/RmStorm/spacenav-ws),
reverse-engineered that protocol and works, but has three structural security
problems this project fixes:

| Problem in spacenav-ws | Fix here |
|---|---|
| No `Origin` check on the WebSocket upgrade - any website open in the same browser can connect to the well-known local address and read raw 3D-mouse motion or spoof camera-control RPCs | Every upgrade request is checked against a server-side allow-list (`src/origins.c`) before the WAMP handshake proceeds; anything else is rejected with `403` |
| The TLS private key is committed to spacenav-ws's public git repo and reused by every installation, so the usual "add a security exception" click provides no real guarantee | A local CA + leaf certificate are generated fresh per installation (`src/tls.c`), and can be properly imported into your browsers' trust stores (`contrib/nss-trust-install.sh`) instead of clicking through a warning |
| `uvx ...@latest` re-fetches unpinned code from PyPI on every start, and the Tampermonkey script is live-loaded from Greasyfork, where anyone with edit access can change it | Compiled, versioned binary; no runtime code fetching. The one-line browser patch is vendored in this repo (`browser-extension/`) |

The protocol logic itself (the WAMP-over-WebSocket handshake and the
mouse-to-camera-matrix math) was reverse-engineered by the spacenav-ws
authors, not by this project - see `controller.c`'s comments for the mapping
back to their `controller.py`/`wamp.py`.

## Architecture

```
spacenavd  --(libspnav, AF_UNIX)-->  spnav-onshape-bridge  --(wss://127.51.68.120:8181, Origin-checked)-->  Onshape tab
```

- `src/spnav_bridge.*` - thin libspnav wrapper for reading motion/button events.
- `src/tls.*` - per-install CA + leaf certificate generation and the server `SSL_CTX`.
- `src/http.*` - minimal HTTP/1.1 parsing for the `/3dconnexion/nlproxy` discovery endpoint and the WebSocket upgrade request.
- `src/ws.*` - RFC6455 handshake and frame codec.
- `src/origins.*` - the `Origin` allow-list check.
- `src/wamp.*` / `src/controller.*` - the WAMP-v1-like message framing and the per-connection handshake/RPC state machine that turns spacenavd motion events into `view.affine` updates.
- `src/mat4.*` - the 4x4 matrix math (rotation/translation/pivot), using Gram-Schmidt re-orthonormalization instead of SVD to avoid a linear-algebra library dependency.
- `third_party/cJSON.*` - vendored, pinned (v1.7.18) JSON library.

## Installing

**Debian/Ubuntu and Arch Linux have packages** - this is the quickest path
and installs the same guided `--doctor` command:

```sh
# Debian/Ubuntu
sudo apt install build-essential devscripts debhelper libspnav-dev libssl-dev libx11-dev
dpkg-buildpackage -us -uc -b
sudo apt install ../spnav-onshape-bridge_*.deb

# Arch Linux
cd packaging/arch && makepkg -s
sudo pacman -U spnav-onshape-bridge-*.pkg.tar.zst
```

Both are validated by full builds+installs in CI on every push (see
`.github/workflows/packaging.yml`), though neither has been submitted to an
actual distribution archive/AUR yet - see [packaging/README.md](packaging/README.md)
for exactly what's still missing for that.

No package for your distro? See "Building from source" below instead -
everything past this point applies either way.

Installing either package prints the checklist below itself; it's also
available any time via `spnav-onshape-bridge --doctor`:

1. Make sure `spacenavd` is running and sees your device (`spnavcfg`, or
   check its log).
2. Run `spnav-onshape-bridge` once. On first run it generates a local CA and
   a leaf certificate under `$XDG_DATA_HOME/spnav-onshape-bridge` (or
   `~/.local/share/spnav-onshape-bridge`) and prints the CA's path.
3. Import that certificate into NSS stores (requires your distro's
   `certutil` tool) - packaged as `nss-trust-install.sh`, installed under
   `/usr/share/spnav-onshape-bridge/` by either package (or
   `contrib/nss-trust-install.sh` when building from source). This imports
   the daemon's local CA with real CA trust and needs no further manual
   certificate steps in either browser - verified with a real headless
   Firefox test; see [BROWSER_TEST.md](BROWSER_TEST.md) for why an earlier
   version of this project needed a manual per-site exception in Firefox and
   no longer does. Restart browsers after trust changes.
4. Enable it as a per-user systemd service so it starts with your session:
   `systemctl --user enable --now spnav-onshape-bridge` (the unit file is
   already in place from either package, or from "Building from source"
   below).
5. **Chromium/Chrome:** open `chrome://extensions`, enable "Developer mode",
   "Load unpacked", select the `browser-extension/` folder (packaged under
   `/usr/share/spnav-onshape-bridge/browser-extension/`, or straight from
   this repo when building from source).
6. **Firefox:** see "Known limitation" below - for now, install a userscript
   manager (e.g. Tampermonkey) and add `browser-extension/onshape-3d-mouse-linux.user.js`
   from this repo (not from Greasyfork).
7. Open an Onshape document and move the mouse.

## Building from source

For distros without a package above, or to hack on the code itself.

```sh
./configure
make
make test             # matrix, controller and WebSocket regression tests
make test-integration  # TLS/HTTP tests with a simulated device connection (Python 3)
```

Requires `libspnav` (built/installed from this project's sibling
[libspnav](https://github.com/FreeSpacenav/libspnav) repo, modified
BSD-3-Clause license) and OpenSSL (Apache-2.0, 3.0 or later - `configure`
checks for this) development headers. Neither is bundled; both are only
dynamically linked at build time.

`./install.sh` automates the rest - installing the binary to `~/.local/bin`,
and steps 2-4 of the checklist above - or do it by hand:

```sh
mkdir -p ~/.local/bin && cp spnav-onshape-bridge ~/.local/bin/
mkdir -p ~/.config/systemd/user && cp contrib/systemd/spnav-onshape-bridge.service ~/.config/systemd/user/
systemctl --user daemon-reload
```

Then continue from step 2 of the checklist above.

## Mouse sensitivity

The default motion sensitivity is 0.35 (35% of the original bridge speed),
applied to rotation, translation and zoom. Accepted values are 0.01 to 10.
Panning is relative to the view - the same deflection moves the same share
of the screen whether you're zoomed in on a screw or looking at the whole
assembly - and all motion is scaled by elapsed time, so speed stays even
however busy the browser is.
This setting belongs to the bridge and therefore applies equally in Firefox
and Chromium. Button-triggered view resets are unaffected. The default is a
starting point for tuning, not a calibration to FreeCAD.

**From the browser (recommended):** open an Onshape document and click the
small gear icon on the right edge (drag it anywhere if it overlaps Onshape's
own controls - position is remembered). Dragging the slider applies the new
value live - move the 3D mouse without closing the panel to feel the change
immediately against the real model. The value is saved under `--state-dir`
and becomes the new default on future runs.

**At startup**, e.g. for scripting or a one-off override:

```sh
./spnav-onshape-bridge --sensitivity 0.2   # gentler
./spnav-onshape-bridge --sensitivity 0.5   # faster than the default
./spnav-onshape-bridge --sensitivity 1     # original speed
```

`--sensitivity` always wins for that run and is never overwritten by a
previously browser-saved value, but it also doesn't overwrite that saved
value - the next run without `--sensitivity` picks the browser-saved one
back up.

## Navigation mode: Object or Fly

The gear panel also has an **Object / Fly** switch, applied live and saved
like the sensitivity (`nav-mode.conf` under `--state-dir`):

- **Object** (default): you hold the model. Push the puck right and the
  model moves right; twist it and the model turns around its centre.
- **Fly**: you are the camera. Push right and the camera moves right (the
  model slides left); push forward to fly in; twist to turn your view in
  place instead of orbiting the model. By default roll is suppressed so
  the horizon stays level; untick **Level horizon** (shown in Fly mode) to
  roll freely. Works best with Onshape's perspective view - in
  orthographic view, flying forward can only act as a zoom, so there
  turning is scaled with the zoom instead: unchanged with the whole model
  in view, proportionally gentler the further you zoom in, so a twist
  sweeps the same share of the screen at any zoom.

At startup: `--nav-mode object` or `--nav-mode fly`, with the same
precedence rules as `--sensitivity` above.

## Known limitation: Firefox extension

Firefox requires Mozilla to sign any extension that's installed permanently;
an unsigned one only loads temporarily (`about:debugging`) until the browser
restarts. So for now, Firefox uses a userscript manager instead of a native
extension (step 6 above) - the vendored script is version-pinned in this
repo, unlike the live Greasyfork version spacenav-ws documents.

A cleaner long-term option: sign the `browser-extension/` folder once via
Mozilla's free "unlisted" self-distribution signing
(`web-ext sign`, requires a free AMO account) and install the resulting
`.xpi` permanently. That's a manual, external step this project can't
automate.

## Security model

- Client TLS and socket I/O is nonblocking. Incomplete handshakes/HTTP requests
  and stalled writes time out after 10 seconds; outgoing queues are bounded.
  Incoming messages are limited to 1 MiB, including fragmented messages, to
  accommodate Onshape’s command icon uploads.
- The daemon refuses to bind anywhere but `127.0.0.0/8` (checked in code, not
  just by convention).
- Every WebSocket upgrade is rejected unless its `Origin` header exactly
  matches the allow-list in `src/origins.c` (currently just
  `https://cad.onshape.com`).
- Only clients identifying themselves as `"Onshape"` or `"WebThreeJS Sample"`
  during the handshake are ever sent mouse events (defense in depth on top of
  the Origin check).
- TLS keys are generated locally per installation, never shared or committed
  anywhere, and stored `0600` under a `0700` directory.
- The systemd user unit additionally sandboxes the process (see
  `contrib/systemd/spnav-onshape-bridge.service`): no new privileges, no
  filesystem access outside its state directory, no address families beyond
  `AF_INET`/`AF_UNIX`, and no non-loopback IP traffic.

## Contributing, security, changes

- [CONTRIBUTING.md](CONTRIBUTING.md) - code style, build/test workflow, what
  a security-relevant PR should include.
- [SECURITY.md](SECURITY.md) - how to report a vulnerability privately.
- [CHANGELOG.md](CHANGELOG.md) - what changed in each release.
- [POSTMORTEM.md](POSTMORTEM.md) / [BROWSER_TEST.md](BROWSER_TEST.md) - the
  debugging history behind the design decisions above, including the ones
  that turned out to be dead ends.

## License

GPLv3 or later (see `COPYING`), matching the spacenav project this is meant
to eventually integrate with.
