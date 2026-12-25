# Linux packages on the openSUSE Build Service

The project `home:Kuhbeat` on build.opensuse.org builds packages of main's head for openSUSE (Tumbleweed, Leap 16.0),
Fedora, Debian, Ubuntu and Arch Linux from the files in this folder. They are copies of the OBS package `kuhbeat`:
change them here and commit them there with `osc commit`, which runs the source services again and rebuilds every
target. Only the account's owners commit to OBS; the credentials never go into this repository.

New commits on main don't need a commit to OBS: `.github/workflows/obs.yml` triggers a service run after every push
to main that changes more than docs and Markdown, with the runservice token (only allowed to do that, for this
package) in the secret `OBS_RUNSERVICE_TOKEN`. Run it by hand from the Actions tab. A new token:
`osc token --create --operation runservice home:Kuhbeat kuhbeat`, then replace the secret.

- `_service` fetches the sources with `obs_scm`, as `tar_scm` can't fetch Git LFS files (fonts, program icon). OBS
  unpacks its archives into the sources folder before a build, so the recipes copy the sources from there.
- `ext/vst3sdk` is `update = none` in `.gitmodules`, so a second `obs_scm` fetches the mirror at its pinned commit.
  When main moves the submodule, change `revision` in `_service` to the new commit.
- `kuhbeat.spec` is the RPM recipe (openSUSE, Fedora), `PKGBUILD` the Arch one, and `kuhbeat.dsc` with the
  `debian.*` files the Debian and Ubuntu one. OBS's Debian builds need a source tarball, and OBS has no service that
  makes one from `obs_scm`'s archives: `kuhbeat.dsc` names `kuhbeat-stub.tar.gz`, which lives only in the OBS package
  (a folder `kuhbeat-stub` with a README), and `debian.rules` copies the real sources.
- Every package installs the program, the plugin host and `resources/` into one folder (`/usr/lib/kuhbeat` or
  `/usr/lib64/kuhbeat`), as the program looks for both next to itself, with `/usr/bin/kuhbeat` linking to it, plus
  a desktop entry, the MIME type of `*.dawproject` files (`kuhbeat-mime.xml`, `application/x-dawproject`), which the
  entry opens, and the program icon. The build checks that the program starts (`--version`).

Watching builds: `osc results home:Kuhbeat kuhbeat` and `osc remotebuildlog home:Kuhbeat kuhbeat <repository> x86_64`.
