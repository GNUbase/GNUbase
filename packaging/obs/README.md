# Linux packages on the openSUSE Build Service

The project `home:CharlieStonemountain:kuhbeat` on build.opensuse.org builds packages of main's head for openSUSE
(Tumbleweed, Leap 16.0), Fedora, Debian, Ubuntu and Arch Linux from the files in this folder. They are copies of the OBS
package `kuhbeat`: change them here and commit them there with `osc commit`, which runs the source services again and
rebuilds every target. Only the account's owners commit to OBS; the credentials never go into this repository.

New commits on main don't need a commit to OBS: `.github/workflows/obs.yml` triggers a service run after every push
to main that changes more than docs and Markdown, with the runservice token (only allowed to do that, for this
package) in the secret `OBS_RUNSERVICE_TOKEN`. Run it by hand from the Actions tab. A new token:
`osc token --create --operation runservice home:CharlieStonemountain:kuhbeat kuhbeat`, then replace the secret.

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
  entry opens, and the program icon. The build checks that the program starts (`--version`). On x86_64 the packages
  also build the 32-bit plugin host, `gnubase-pluginhost-x86`, with `-DGNUBASE_BRIDGES=x86`, and install it next
  to `gnubase-pluginhost` (#3079, [docs/features/plugin-bridges.md](../../docs/features/plugin-bridges.md)): the build
  needs the distributions' 32-bit C and C++ libraries (`g++-multilib` on Debian and Ubuntu, `glibc-devel-32bit` and
  `libstdc++-devel-32bit` on openSUSE, `gcc-multilib` and `lib32-glibc` on Arch), and the 32-bit runtime libraries
  are a Recommends/optdepends, not a hard dependency. The build checks that the x86 host is a 32-bit program
  (`readelf -h`). Fedora's packages come without it: OBS's Fedora x86_64 repositories have no i686 packages.

Watching builds: `osc results home:CharlieStonemountain:kuhbeat kuhbeat` and
`osc remotebuildlog home:CharlieStonemountain:kuhbeat kuhbeat <repository> x86_64`.
