# Plugin bridges

A plugin is a library for one processor architecture, and a process can only load libraries of its own. Third-party
plugins run in plugin host processes anyway ([plugin-hosting.md](plugin-hosting.md)), so GNUbase runs plugins of another
architecture in a **bridge**: `gnubase-pluginhost` built for that architecture. The IPC protocol has the same layout in
every process ([architecture.md](../architecture.md), "Plugin hosting and IPC"), so a bridge is the same program as the
native host, from the same source, with the same format adapters. ARA is available in native hosts only. CLAP and VST3
plug-ins with ARA can still run as ordinary plug-ins in a bridge, which omits the ARA host and its audio-file library.

| GNUbase | Bridges | For |
|---|---|---|
| Windows x64 | `gnubase-pluginhost-x86.exe` | 32-bit plugins (#151) |
| Windows ARM64 | `gnubase-pluginhost-x64.exe`, `gnubase-pluginhost-x86.exe` | plugins without an ARM64 library, which Windows emulates (#153) |
| Linux x86_64 | `gnubase-pluginhost-x86` | 32-bit plugins (#151) |
| macOS on Apple Silicon | `gnubase-pluginhost-x64` | plugins without an arm64 library, which Rosetta runs (#152) |

GNUbase on an Intel Mac has none, and macOS runs no 32-bit programs.

## Which host runs a plugin

`src/engine/plugins/pluginbinary.h` decides by the plugin file, not by its folder or a setting. `pluginArchitectures`
reads the architecture from the header of the library (the machine field of a Windows, an ELF or a Mach-O file; a
universal macOS library has several), or from all libraries of a bundle: those in the folder itself (LV2) and in
`Contents/<architecture>-<system>` (VST3). On macOS a bundle's libraries in `Contents/MacOS` count alone, as its other
folders may have helper programs for other architectures. `bridgeFor` picks the native host whenever the file has a
library for it, then the x64 bridge, then the x86 one. A file with none of these goes to the native host, whose load
error says what is wrong with it. An ARM64EC library says x64 in its header and runs in the x64 bridge.

- **Scan.** `PluginScanner` scans a file in the host that will run it, so a 32-bit plugin becomes known, is cached and
  gets on the blocklist like any other. A scan without paths also searches the 32-bit programs' folder on Windows
  (`%CommonProgramFiles(x86)%\CLAP` and `\VST3`) and `/usr/lib32/clap` and `/usr/lib32/vst3` on Linux. 32-bit FST
  plugins are found in the FST folders ([fst-adapter.md](fst-adapter.md)).
- **The same plugin twice.** Both builds of a plugin have one id. The native file is the one the plugin manager keeps,
  whichever it finds first, with its name and version, so a project made with the 32-bit build opens with the native one
  once that is installed; their states are the same.
- **Hosting modes.** `HostManager` groups the plugins as the hosting mode says, but a process has one architecture: the
  groups of a bridge have its name behind them, e.g. `vendor:ACME (x86)` in `pluginhost.get`. Moving, reloading, crash
  recovery and deadlines are those of every plugin host.
- **A missing bridge** fails the plugin with a message that names the program. The scan tries the file again at the next
  start, as it does whenever no plugin host could be started. A Mac without Rosetta can't start the bridge either: then
  the message says how to install it.

## Building

`GNUBASE_BRIDGES` lists the bridges of a build: `x86` by default on Windows x64, `x64;x86` on Windows ARM64, `x64` in a
macOS build that has an arm64 part, also in a universal one, and none on
Linux, where the 32-bit C++ libraries have to be installed first (`g++-multilib` on Debian and Ubuntu); configure with
`-DGNUBASE_BRIDGES=x86` there. A CMake build has one architecture, so `cmake/bridges.cmake` adds each bridge as an
external project that builds this source folder once more, in `build/<preset>/bridge-<architecture>`, with
`GNUBASE_BRIDGE_HOST` set: then only the plugin host and what it links is built, without devices, UI or engine, and on
Linux without any library that would have to be there as 32-bit. The programs go next to the native ones, so whoever
packages the `bin` folder has them. On Windows the bridge brings `gnubase-crashdump-<architecture>.exe`, since the crash
handler passes it pointers of its own size ([crash-reports.md](crash-reports.md)). The Linux distribution packages in
`packaging/obs` for openSUSE, Debian, Ubuntu and Arch build the x86 bridge on x86_64 and install
`gnubase-pluginhost-x86` next to `gnubase-pluginhost` (#3079); Fedora's packages come without it (#3281), as OBS's
Fedora x86_64 repositories hold no i686 packages to build it with, and the spec's `with_x86` switch is off there. The
recipes take the distributions' 32-bit C and C++ libraries as build dependencies (GCC's own 32-bit files among them)
and the 32-bit runtime libraries as an optional package (`Recommends` or `optdepends`), keeping the x86 host out of
the automatic dependency analysis (`__requires_exclude_from` in the spec, `dh_shlibdeps -X` in the Debian rules), and
other architectures stay without it.

The 32-bit hosts compute with SSE2, not with the x87 unit, so that a plugin compiled into both gives the same samples
up to the C library's math functions. On Linux the 32-bit host sets the 32-bit personality, with which `uname` says
`i686`: the VST3 SDK names the folder of a bundle's library after it (`i686-linux`).

## Tests

`tests/pluginbridge_tests.cpp`, tag `[bridge]`: architectures from Windows and Linux libraries, bundles and damaged
files, and from macOS ones, universal ones too; the message for a missing bridge; and for each bridge of the build, with
that architecture's build of the test plugins as CLAP, VST3 and FST, on macOS as Audio Units too: a scan that finds the
native build's plugin id, audio through the bridge compared with the native build, a process of its own for the same
vendor, a state that the native build loads and saves again unchanged, a move to another hosting mode, and the plugin
manager preferring the native file. For bridged CLAP and VST3 plug-ins with ARA, the scan and the loaded instance both
omit that capability. CI runs the tests on Windows x64 and Linux. `.github/workflows/windows-arm64.yml` runs them on
Windows ARM64 once a week and for pull requests that change the bridges, and
`.github/workflows/macos-plugins.yml` does on Apple Silicon, together with the Audio Unit adapter's tests.
