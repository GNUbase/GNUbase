# Dependencies

Third-party code lives in `ext/` as git submodules. Only GPLv3-compatible licenses are allowed; [third-party.md](third-party.md) lists every component with its license. Add new ones there too.

## Forks

SDL and RmlUi are forked to the GNUbase account so we can carry our own changes.

| Submodule | Fork | Upstream | Branch | Pinned at |
|---|---|---|---|---|
| `ext/SDL` | [GNUbase/SDL](https://github.com/GNUbase/SDL) | [libsdl-org/SDL](https://github.com/libsdl-org/SDL) | `gnubase` | `release-3.4.18`, plus `SDL_StartTextDrag`, which starts the window system's drag-and-drop on Wayland ([features/cross-window-drags.md](features/cross-window-drags.md)) |
| `ext/RmlUi` | [GNUbase/RmlUi](https://github.com/GNUbase/RmlUi) | [mikke89/RmlUi](https://github.com/mikke89/RmlUi) | `gnubase` | `6.3`, plus upstream's fix for vector indexing (e74ad4ed), which GCC's optimizer broke transforms without, the effects in the SDL_GPU renderer ([render-backend.md](render-backend.md#effects-in-sdl_gpu-285)), `currentColor` drawn white in the SVG plugin ([features/svg.md](features/svg.md)), the SVG plugin's 9-slice decorator with file names relative to the style sheet ([features/themes.md](features/themes.md)), a hit test that gives a mouse pixel to the element under the pixel's centre ([features/ui-automation.md](features/ui-automation.md)), the SDL backend's horizontal wheel, elements replaced during an event kept until the next update, as unloaded documents are, since the event may be the replaced control's own ([features/ui-lua.md](features/ui-lua.md)), a drop-down that may be removed while it is open or, within limits, by its own change event ([features/ui-lua.md](features/ui-lua.md)), a click into a text field's placeholder that doesn't read past the empty value, and moved elements that forget the offset parents they leave behind (#3320) |

Rules:
- GNUbase changes are commits on the fork's `gnubase` branch: small, focused and written so they could be sent upstream.
- The fork's default branch stays an untouched mirror of upstream.
- Never force-push `gnubase`. Older GNUbase commits must still be able to check out the submodule commit they pinned.
- The GNUbase repository pins an exact submodule commit. `branch = gnubase` in `.gitmodules` only matters for `git submodule update --remote`.

## Patched until forked

Rubber Band Library needs changes for real-time safety, for a complete reset and for very short audio (see [time-stretch.md](time-stretch.md#real-time-safety)), but has no GNUbase fork yet. Until it has, the submodule points at the official repository, and the changes are one patch file that the build applies.

| Submodule | Upstream | Pinned at | Patch |
|---|---|---|---|
| `ext/rubberband` | [breakfastquay/rubberband](https://github.com/breakfastquay/rubberband) | `v4.0.0` | `ext/patches/rubberband.patch` |

- At configure time, `src/engine/CMakeLists.txt` copies Rubber Band's sources into the build folder and applies the patch with `git apply`, again whenever the patch or a file it changes is new. Configuring fails if the patch stops applying.
- To change the patch, apply it in `ext/rubberband` (`git apply ../patches/rubberband.patch`; add `--ignore-whitespace` where Git checks files out with CRLF line endings), edit, write the diff back (`git diff > ../patches/rubberband.patch`, keeping the header lines) and revert the submodule (`git apply -R ../patches/rubberband.patch`).
- When updating Rubber Band, check that the patch still applies, and drop the parts upstream has fixed.
- The rules above want a fork. Once a maintainer creates GNUbase/rubberband, the patch becomes commits on its `gnubase` branch, the submodule points at the fork, and the patch file and the copy step go.

## VST3 SDK

The VST3 SDK is used unchanged, from mirrors in the GNUbase account: the SDK's own repository names its vendor, which GNUbase never writes (CLAUDE.md, "Source of truth and naming"). `ext/vst3sdk` is [GNUbase/vst3sdk](https://github.com/GNUbase/vst3sdk), pinned at `v3.8.1_build_84`. The SDK is under the MIT license since `v3.8.0_build_66`. Its own submodules have relative URLs, so they resolve to the GNUbase mirrors too (`vst3_base`, `vst3_cmake`, `vst3_pluginterfaces`, `vst3_public_sdk`, ...).

GNUbase needs only `base`, `cmake`, `pluginterfaces` and `public.sdk`, not the SDK's documentation, tutorials or GUI library. So `.gitmodules` sets `update = none` for `ext/vst3sdk`, which a recursive update skips, and the SDK is fetched with two extra commands (see [Cloning](#cloning)). CMake stops with these commands if the SDK is missing: the plugin host's VST3 adapter needs it in every build.

The test plugins use only the interface headers in `pluginterfaces` (the `vst3-sdk` target) and implement the interfaces themselves. The VST3 adapter of the plugin host (`src/pluginhost/vst3`, #68) also builds two static libraries from the SDK, defined in the top-level `CMakeLists.txt`: `vst3-interfaces`, the interface ids, and `vst3-hosting`, the module loader, the host classes (host application, messages, attribute lists) and the string conversion of `public.sdk/source`. The adapter's own test plugin (`tests/vst3adapter`) links `vst3-interfaces`. The SDK's C++ namespace also names the vendor, so GNUbase code never writes it either: CMake reads it from `pluginterfaces/base/funknown.h` and passes it as the compile definition `GNUBASE_VST3_NS` (the `vst3-sdk` target), and `src/pluginhost/vst3/vst3ns.h` makes it available as `namespace vst`. Code includes that header and writes `vst::FUnknown`, `vst::Vst::IComponent` and so on.

To update the SDK, the maintainers update the mirrors first; then check out the new tag in `ext/vst3sdk`, update its four submodules and commit `ext/vst3sdk`.

## Other dependencies

Used unchanged, pinned to an upstream release tag.

| Submodule | Upstream | Pinned at |
|---|---|---|
| `ext/Catch2` | [catchorg/Catch2](https://github.com/catchorg/Catch2) | `v3.16.1` |
| `ext/json` | [nlohmann/json](https://github.com/nlohmann/json) | `v3.12.0` |
| `ext/dr_libs` | [mackron/dr_libs](https://github.com/mackron/dr_libs) | `wav-0.14.5` (also has dr_flac 0.13.3 and dr_mp3 0.7.3) |
| `ext/faad2` | [knik0/faad2](https://github.com/knik0/faad2) | `2.11.4` |
| `ext/velociloops` | [kunitoki/VelociLoops](https://github.com/kunitoki/VelociLoops) | commit `f77609e`; it has no release tags |
| `ext/stb` | [nothings/stb](https://github.com/nothings/stb) | commit `003501f`; stb has no release tags |
| `ext/flac` | [xiph/flac](https://github.com/xiph/flac) | `1.5.0` |
| `ext/ogg` | [xiph/ogg](https://github.com/xiph/ogg) | `v1.3.6` |
| `ext/vorbis` | [xiph/vorbis](https://github.com/xiph/vorbis) | `v1.3.7`, with one line added at configure time (below) |
| `ext/lame` | [lameproject/lame](https://github.com/lameproject/lame), the LAME project's mirror of its Subversion repository | commit `258a20f` (release 3.100); the mirror has no tags |
| `ext/r8brain` | [avaneev/r8brain-free-src](https://github.com/avaneev/r8brain-free-src) | `version-6.5` |
| `ext/pugixml` | [zeux/pugixml](https://github.com/zeux/pugixml) | `v1.16` |
| `ext/miniz` | [richgel999/miniz](https://github.com/richgel999/miniz) | `3.1.2` |
| `ext/libmysofa` | [GNUbase/libmysofa](https://github.com/GNUbase/libmysofa) | commit `70b077a`, release 1.3.5 without its tests, sample files and editor files; it reads SOFA files for the Ambisonics decoder ([features/surround.md](features/surround.md)) |
| `ext/cpp-httplib` | [yhirose/cpp-httplib](https://github.com/yhirose/cpp-httplib) | `v0.61.0` |
| `ext/lua` | [lua/lua](https://github.com/lua/lua) (the Lua team's repository) | `v5.4.9` |
| `ext/lunasvg` | [sammycage/lunasvg](https://github.com/sammycage/lunasvg) | commit `470e78e`, `v3.5.0` and its fixes since, among them the build option that keeps SVGs from reading files |
| `ext/ara/ARA_API`, `ext/ara/ARA_Library` | [Celemony/ARA_API](https://github.com/Celemony/ARA_API), [Celemony/ARA_Library](https://github.com/Celemony/ARA_Library) | `releases/2.3.0` |
| `ext/clap` | [free-audio/clap](https://github.com/free-audio/clap) | `1.2.10` |
| `ext/fst` | [zmoelnig/FST](https://git.iem.at/zmoelnig/FST), on the GitLab server of its author's institute | `v0.177.0` |
| `ext/link` | [Ableton/link](https://github.com/Ableton/link) | `Link-4.1.1`, with the standalone Asio it pins as a submodule |
| `ext/lilv` | [lv2/lilv](https://github.com/lv2/lilv) | `v0.28.0` |
| `ext/lv2` | [lv2/lv2](https://github.com/lv2/lv2) | `v1.18.10` |
| `ext/serd` | [drobilla/serd](https://github.com/drobilla/serd) | `v0.32.10` |
| `ext/sord` | [drobilla/sord](https://github.com/drobilla/sord) | `v0.16.22` |
| `ext/sratom` | [lv2/sratom](https://github.com/lv2/sratom) | `v0.6.22` |
| `ext/zix` | [drobilla/zix](https://github.com/drobilla/zix) | `v0.8.2` |
| `ext/asio` | [GNUbase/asio](https://github.com/GNUbase/asio), a mirror of [audiosdk/asio](https://github.com/audiosdk/asio), a copy of the ASIO SDK's download | commit `496a076` (SDK 2.3.4) |

The ASIO SDK is only published as a download on its vendor's website, which has no git repository; `ext/asio` is GNUbase's mirror of a third party's copy of that download, with one commit and no tags, so the pinned commit can't disappear. GNUbase uses only its headers (`ext/asio/common`), and only on Windows. Its files name the vendor, which GNUbase's own files never do, so the SDK stays in its submodule and is never copied into the tree.

FST is the only submodule that isn't on GitHub: every fresh clone, CI's too, needs `git.iem.at`. The one mirror on GitHub is of 2020 and lacks much of the interface. If the server turns out to be unreliable, a maintainer can mirror it in the GNUbase account, as with the VST3 SDK. GNUbase uses only the header `ext/fst/fst/fst.h`. It names the interface's vendor in comments, which GNUbase's own files never do. Constants that the header doesn't know are not used, except the number of one host call (`src/pluginhost/fst/fstapi.h`).

libvorbis 1.3.7 leaks 3 KB for every 5.1 file it writes: it sets up the LFE channel's residue twice and forgets the first one. `src/engine/CMakeLists.txt` writes a copy of `lib/vorbisenc.c` that frees it into the build folder and compiles that. Configuring fails if the line it changes is no longer there; drop the copy once upstream has a fix.

LAME is developed in [Subversion](https://sourceforge.net/p/lame/svn/), which a git submodule can't point at, and its git mirror ends in 2020, before release 4. The pinned commit's `libmp3lame` is the same as in the Subversion tag `RELEASE__3_100`.

lilv and what it needs build with Meson upstream. `cmake/pluginsdks.cmake` compiles their sources into one static library instead, on Linux only; they find out about the system in their headers and need no configuration.

`ext/json`, `ext/flac`, `ext/ogg`, `ext/vorbis`, `ext/lame`, `ext/cpp-httplib`, `ext/lua`, and `ext/lilv` with the five below it are shallow submodules (`shallow = true` in `.gitmodules`): their full history is large and never needed. dr_libs tags each library separately, so the pin is the newest tag whose commit has the newest release of all three; stb has no tags, so it is pinned to a commit. Lua is compiled as C++ (see the top-level `CMakeLists.txt`), so a Lua error unwinds C++ code with an exception and destructors run; include its C headers (`lua.h`, `lauxlib.h`, `lualib.h`), not `lua.hpp`. In the JSON library, implicit conversions are off (`JSON_ImplicitConversions`), so values are read with `get<T>()`.

To update one, check out the new tag inside the submodule and commit the new submodule commit:

```bash
cd ext/Catch2
git fetch --tags
git checkout v3.17.0      # the new release tag
cd ../..
git add ext/Catch2
git commit -m "Update Catch2 to v3.17.0"
```

## Runtime dependencies

What installers and packages have to ship or depend on, beyond the C++ runtime:

- **Linux: `libatomic.so.1`** (GCC's atomic library). Rubber Band asks whether `std::atomic<double>` is lock-free, which links `libatomic` where the compiler can't answer that inline, as Clang on Linux can't. `src/engine/CMakeLists.txt` adds it only when needed. Ableton Link asks the same of its atomics, so on Linux it always links it. Distribution packages depend on `libatomic1` (Debian, Ubuntu) or `libatomic` (Fedora); a self-contained bundle (AppImage, tarball) ships the library.

## Cloning

```bash
git clone --recursive https://github.com/GNUbase/GNUbase.git
cd GNUbase
git submodule update --init --checkout ext/vst3sdk
git -C ext/vst3sdk submodule update --init base cmake pluginterfaces public.sdk
```

In an existing clone:

```bash
git submodule update --init --recursive
git submodule update --init --checkout ext/vst3sdk
git -C ext/vst3sdk submodule update --init base cmake pluginterfaces public.sdk
```

The recursive update skips the VST3 SDK, so the last two commands fetch only the parts of it GNUbase needs (see [VST3 SDK](#vst3-sdk)).

## Changing a fork

```bash
cd ext/SDL
git switch gnubase
# edit, build, test, commit
git push origin gnubase
cd ../..
git add ext/SDL
git commit -m "SDL: <what changed>"
```

## Updating to a new upstream release

The example updates SDL; RmlUi works the same way with its own upstream URL and tag.

```bash
cd ext/SDL
git remote add upstream https://github.com/libsdl-org/SDL.git   # once per clone
git fetch upstream --tags
git switch gnubase
git merge release-3.4.20      # the new release tag; resolve conflicts, run all tests
git push origin gnubase
cd ../..
git add ext/SDL
git commit -m "Update SDL to release-3.4.20"
```

Then update the "Pinned at" column above. Merging (instead of rebasing) keeps every previously pinned commit reachable.

## Sending a change upstream

Create a branch from the upstream default branch, cherry-pick the commit from `gnubase`, push it to the fork and open a pull request against the upstream repository.
