# Third-party components

GNUbase is licensed under the GPL-3.0-or-later, so everything that goes into it must be under a license compatible with the GPLv3. This page lists every third-party component in the repository and its license. Add new components here in the same pull request that adds them; [dependencies.md](dependencies.md) explains how submodules are added and updated.

## Components

| Component | Where | Used for | In the app | License | License text |
|---|---|---|---|---|---|
| [SDL 3](https://github.com/libsdl-org/SDL) | `ext/SDL` (GNUbase fork) | windows, input, graphics | yes, linked statically | zlib | `ext/SDL/LICENSE.txt` |
| [RmlUi](https://github.com/mikke89/RmlUi) | `ext/RmlUi` (GNUbase fork) | user interface (core, debugger and Lua plugin), and from its `Backends` folder the SDL input code and the SDL_GPU renderer | yes, linked statically | MIT | `ext/RmlUi/LICENSE.txt` |
| [FreeType](https://freetype.org) | `ext/freetype` (2.15.0) | rendering text for RmlUi's font engine | yes, linked statically | FreeType License or GPL-2.0-or-later, at the user's choice | `ext/freetype/LICENSE.TXT`, `ext/freetype/docs/FTL.TXT` and `ext/freetype/docs/GPLv2.TXT` |
| [LunaSVG](https://github.com/sammycage/lunasvg) | `ext/lunasvg` (3.5.0 and later fixes) | rasterizing SVG icons and graphics for RmlUi's SVG plugin ([features/svg.md](features/svg.md)) | yes, linked statically | MIT | `ext/lunasvg/LICENSE` |
| [SADIE II Database](https://www.york.ac.uk/sadie-project/database.html) (KU100 subject), version 2-2, Zenodo record [12092466](https://doi.org/10.5281/zenodo.12092466) | `resources/hrtf/sadie-ii-ku100.hrtf`, derived from its 48 kHz HRIRs with `tools/hrtf/make_sadie_hrtf.py` | the built-in HRTF filters of the Ambisonics decoder's Headphones mode ([features/surround.md](features/surround.md)) | yes, as a binary data file | Apache-2.0 | `resources/hrtf/LICENSE.txt` |
| [Inter](https://github.com/rsms/inter) 4.1 | `resources/fonts/Inter` | the user interface's text | yes, as font files | SIL Open Font License 1.1 | `resources/fonts/Inter/OFL.txt` |
| [JetBrains Mono](https://github.com/JetBrains/JetBrainsMono) 2.304 | `resources/fonts/JetBrainsMono` | time and counter displays | yes, as font files | SIL Open Font License 1.1 | `resources/fonts/JetBrainsMono/OFL.txt` |
| [Noto Sans Symbols](https://github.com/notofonts/symbols) 2.003 | `resources/fonts/NotoSansSymbols` | symbols the other fonts lack, such as ♯ and ♭ | yes, as font files | SIL Open Font License 1.1 | `resources/fonts/NotoSansSymbols/OFL.txt` |
| [JSON for Modern C++](https://github.com/nlohmann/json) | `ext/json` | JSON in the engine API | yes, header-only | MIT | `ext/json/LICENSE.MIT` |
| [dr_libs](https://github.com/mackron/dr_libs): dr_wav, dr_flac, dr_mp3 | `ext/dr_libs` | reading WAV, RF64, AIFF, FLAC and MP3 files | yes, compiled in | Unlicense (public domain) or MIT-0, at the user's choice | `ext/dr_libs/LICENSE` |
| [FAAD2](https://github.com/knik0/faad2) | `ext/faad2` (2.11.4) | decoding AAC in M4A, MP4 and ADTS files ([features/aac-import.md](features/aac-import.md)) | yes, compiled in | GPL-2.0-or-later | `ext/faad2/COPYING` |
| [VelociLoops](https://github.com/kunitoki/VelociLoops) | `ext/velociloops` (commit `f77609e`) | reading REX and REX2 loops ([features/file-import.md](features/file-import.md#rex-loops)) | yes, compiled in | Unlicense (public domain) | `ext/velociloops/LICENSE` |
| [stb](https://github.com/nothings/stb) | `ext/stb` | `stb_image` reads image files for UI textures and `stb_image_write` writes screenshots as PNG | yes, compiled in | MIT or Unlicense (public domain), at the user's choice | `ext/stb/LICENSE` |
| [libFLAC](https://github.com/xiph/flac) | `ext/flac` | writing FLAC files | yes, linked statically | BSD-3-Clause | `ext/flac/COPYING.Xiph` |
| [libvorbis](https://github.com/xiph/vorbis) | `ext/vorbis` | reading and writing Ogg Vorbis files | yes, linked statically | BSD-3-Clause | `ext/vorbis/COPYING` |
| [libogg](https://github.com/xiph/ogg) | `ext/ogg` | the container of Ogg Vorbis files, for libvorbis | yes, linked statically | BSD-3-Clause | `ext/ogg/COPYING` |
| [LAME](https://lame.sourceforge.io) 3.100 | `ext/lame` | writing MP3 files | yes, linked statically | LGPL-2.0-or-later | `ext/lame/COPYING` |
| [r8brain-free-src](https://github.com/avaneev/r8brain-free-src) | `ext/r8brain` | sample-rate conversion | yes, linked statically | MIT | `ext/r8brain/LICENSE` |
| [Rubber Band Library](https://breakfastquay.com/rubberband/) | `ext/rubberband` (patched with `ext/patches/rubberband.patch`, see [dependencies.md](dependencies.md)) | time-stretching and pitch-shifting ([time-stretch.md](time-stretch.md)) | yes, linked statically | GPL-2.0-or-later | `ext/rubberband/COPYING` |
| [pugixml](https://github.com/zeux/pugixml) | `ext/pugixml` | reading and writing DAWproject's XML | yes, linked statically | MIT | `ext/pugixml/LICENSE.md` |
| [miniz](https://github.com/richgel999/miniz) | `ext/miniz` | reading and writing DAWproject's ZIP container | yes, linked statically | MIT | `ext/miniz/LICENSE` |
| [libmysofa](https://github.com/GNUbase/libmysofa) | `ext/libmysofa` (GNUbase's copy of 1.3.5 without its tests and sample files) | reading SOFA files, the measured head-related transfer functions the Ambisonics decoder decodes with ([features/surround.md](features/surround.md)) | yes, linked statically; its gzip reader takes zlib's interface from miniz | BSD-3-Clause | `ext/libmysofa/LICENSE` |
| [Lua](https://www.lua.org) | `ext/lua` | scripting | yes, linked statically | MIT | the end of `ext/lua/lua.h` |
| [cpp-httplib](https://github.com/yhirose/cpp-httplib) | `ext/cpp-httplib` | the MCP server's HTTP transport | yes, header-only | MIT | `ext/cpp-httplib/LICENSE` |
| [Ableton Link](https://github.com/Ableton/link) | `ext/link` (4.1.1) | tempo, beat and start/stop sync with other applications ([features/link.md](features/link.md)) | yes, header-only | GPL-2.0-or-later, the open option of its dual license (the other is proprietary) | `ext/link/LICENSE.md` |
| [CLAP](https://github.com/free-audio/clap) | `ext/clap` | the CLAP plugin interface, for the CLAP adapter of the plugin host and the test plugins | yes, in `gnubase-pluginhost`; header-only | MIT | `ext/clap/LICENSE` |
| [ARA API](https://github.com/Celemony/ARA_API) and [ARA Library](https://github.com/Celemony/ARA_Library) 2.3.0 | `ext/ara` | the ARA 2 plugin interfaces and their C++ host classes, for plugins that edit audio clips ([features/extensions.md](features/extensions.md)); the plugin classes, for the ARA test plugin | yes, in `gnubase-pluginhost`, linked statically: the interfaces and the host classes | Apache-2.0 | `ext/ara/ARA_API/LICENSE.txt`, `ext/ara/ARA_Library/LICENSE.txt` |
| [VST3 SDK](https://github.com/GNUbase/vst3sdk) | `ext/vst3sdk` (GNUbase mirror, [dependencies.md](dependencies.md#vst3-sdk)) | the VST3 plugin interfaces, for the VST3 adapter of the plugin host and the test plugins; the module loader and host classes, for the adapter | yes, in `gnubase-pluginhost`, linked statically (the interfaces and parts of `public.sdk`) | MIT | `ext/vst3sdk/LICENSE.txt` |
| [lilv](https://github.com/lv2/lilv) | `ext/lilv` | finding, reading and loading LV2 plugins, for the LV2 adapter of the plugin host ([features/lv2-adapter.md](features/lv2-adapter.md)) | Linux only: in `gnubase-pluginhost`, linked statically | ISC | `ext/lilv/COPYING` |
| [LV2](https://github.com/lv2/lv2) | `ext/lv2` | the LV2 plugin interface, for lilv, the LV2 adapter and its test plugins | Linux only: its headers, in `gnubase-pluginhost` | ISC | `ext/lv2/COPYING` |
| [Serd](https://github.com/drobilla/serd), [Sord](https://github.com/drobilla/sord), [Sratom](https://github.com/lv2/sratom), [Zix](https://github.com/drobilla/zix) | `ext/serd`, `ext/sord`, `ext/sratom`, `ext/zix` | what lilv is made of: reading and writing Turtle, its statements, atoms as Turtle, and utilities | Linux only: in `gnubase-pluginhost`, linked statically | ISC | `COPYING` in each folder |
| [FST](https://git.iem.at/zmoelnig/FST) 0.177.0 | `ext/fst` | the VST2-compatible plugin interface, for the FST adapter of the plugin host and the test plugins | yes, in `gnubase-pluginhost`; header-only | GPL-3.0-or-later | `ext/fst/LICENSE` |
| [ASIO SDK](https://github.com/GNUbase/asio) 2.3.4 | `ext/asio` (GNUbase mirror, [dependencies.md](dependencies.md)) | the ASIO audio backend | Windows only: its headers | GPL-3.0-only, the open option of its dual license (the other is proprietary) | `ext/asio/LICENSE.txt` |
| [Catch2](https://github.com/catchorg/Catch2) | `ext/Catch2` | tests | no, only test programs | BSL-1.0 | `ext/Catch2/LICENSE.txt` |

The Windows MIDI Services API is a part of Windows that GNUbase loads at run time where it is there ([features/windows-midi-services.md](features/windows-midi-services.md)); GNUbase ships nothing of it. `src/platform/midi/wmsabi.h` declares the interfaces it calls after the API's definitions in [microsoft/MIDI](https://github.com/microsoft/MIDI) (tag `inbox-preview-15`), which are under the MIT license, copyright (c) Microsoft Corporation.

The ASIO SDK is licensed under the GPL version 3 only, without "or later", so Windows builds of GNUbase, which include it, can be distributed under the GPLv3 only. The rest of GNUbase stays GPL-3.0-or-later.

The SADIE II filters in `resources/hrtf` are derived from measurements copyright 2018 The University of York, developed
at The Audio Lab, University of York, UK by Cal Armstrong, Lewis Thresh and Gavin Kearney as part of the SADIE Project,
licensed under the Apache License 2.0 and reduced to first- to fourth-order binaural filters for the 26-point Lebedev
grid. The measurements are from the SADIE II Database, version 2-2, Zenodo record 12092466
(https://doi.org/10.5281/zenodo.12092466). Binary releases must include its copyright notice and license text
(`resources/hrtf/README.md` and `resources/hrtf/LICENSE.txt`) and refer to the original dataset, as its license asks: C.
Armstrong, L. Thresh and G. Kearney, "A Perceptual Evaluation of Individual and Non-Individual HRTFs: A Case Study of
the SADIE II Database", Applied Sciences 8(11), 2029, https://doi.org/10.3390/app8112029.

Some of these bundle code from other projects under its own license:

| Bundled in | Component | Where | License |
|---|---|---|---|
| SDL | HIDAPI | `ext/SDL/src/hidapi` | BSD-3-Clause, GPL-3.0 or the original HIDAPI license, at the user's choice |
| SDL | yuv2rgb | `ext/SDL/src/video/yuv2rgb` | BSD-3-Clause |
| RmlUi | itlib and robin_hood containers | `ext/RmlUi/Include/RmlUi/Core/Containers` | MIT |
| RmlUi | Courier Prime Code font, embedded in the debugger | `ext/RmlUi/Source/Debugger` | SIL Open Font License 1.1 |
| FreeType | zlib, for compressed fonts | `ext/freetype/src/gzip` | zlib |
| FreeType | BDF and PCF drivers, and `fthash` | `ext/freetype/src/bdf`, `ext/freetype/src/pcf`, `ext/freetype/src/base/fthash.c` | X11-style permissive license, in each folder's README |
| FreeType | code taken from HarfBuzz for the auto-hinter | `ext/freetype/src/autofit/ft-hb-*` | Old MIT |
| LunaSVG | PlutoVG, its 2D vector graphics library | `ext/lunasvg/plutovg` | MIT (`ext/lunasvg/plutovg/LICENSE`) |
| PlutoVG | FreeType's rasterizer and stroker | `ext/lunasvg/plutovg/source/plutovg-ft-*` | FreeType License (`ext/lunasvg/plutovg/source/FTL.TXT`) |
| PlutoVG | stb_image, stb_image_write and stb_truetype | `ext/lunasvg/plutovg/source/plutovg-stb-*` | MIT or Unlicense (public domain), at the user's choice |
| Rubber Band Library | Speex resampler, KissFFT, SSE and NEON math functions, getopt, float_cast | `ext/rubberband/src/ext` | permissive licenses, in each folder; GNUbase's build compiles none of them (it uses Rubber Band's built-in FFT and resampler) |
| Ableton Link | Asio, the standalone networking library (not the ASIO SDK) | `ext/link/modules/asio-standalone`, a submodule of its own | BSL-1.0 (`LICENSE_1_0.txt`) |
| r8brain-free-src | Takuya Ooura's FFT | `ext/r8brain/fft4g.h` | free to use, copy, modify and distribute for any purpose; see the file's header |
| VelociLoops | Takuya Ooura's FFT | `ext/velociloops/src/fft8g.h` | free to use, copy, modify and distribute for any purpose |

The JSON library's repository also contains files under Apache-2.0, BSD-3-Clause and GPL-3.0 (its `LICENSES` folder). The headers GNUbase includes are all MIT. The FLAC repository also contains programs under GPL-2.0-or-later and documentation under GFDL; GNUbase builds only libFLAC. Of LAME, GNUbase builds only the encoder library `libmp3lame`, without its frontend, its decoder (mpglib) and its assembler code. Of stb, GNUbase uses only `stb_image.h` and `stb_image_write.h`. r8brain-free-src also contains PFFFT (FFTPACK license), which GNUbase doesn't build: it uses the built-in Ooura FFT. FAAD2 asks that its copyright message read "Code from FAAD2 is copyright (c) Nero AG, www.nero.com"; GNUbase builds its decoder library only, not its command-line programs. Of the VST3 SDK, GNUbase fetches only `base`, `cmake`, `pluginterfaces` and `public.sdk`, each MIT with its own `LICENSE.txt`. It builds the interfaces in `pluginterfaces` and, from `public.sdk`, the module loader, the host classes and the string conversion ([dependencies.md](dependencies.md#vst3-sdk)); the SDK's GUI library, documentation and tutorials are not fetched.

## Why these licenses are compatible

- **zlib, MIT, ISC, BSD-3-Clause and BSL-1.0** are permissive licenses that the Free Software Foundation lists as GPL-compatible.
- **Apache-2.0** is compatible with version 3 of the GPL, though not with version 2.
- **Unlicense and MIT-0** put the code in the public domain or allow everything without conditions, so they are compatible with any license.
- **GPL-3.0** is GNUbase's own license; HIDAPI is used under it or under BSD-3-Clause.
- **GPL-2.0-or-later** lets Rubber Band Library, FAAD2 and Ableton Link be used under the GPL-3.0, GNUbase's license. The authors of Rubber Band Library and Link also offer them under a proprietary license, which GNUbase doesn't need.
- **LGPL-2.0-or-later** lets LAME be used under any later version of the LGPL, and all of them allow using the library under the GPL-3.0 instead.
- **FreeType** may be used under GPL-2.0-or-later, and so under the GPL-3.0, or under the FreeType License, a BSD-style license that its authors state is compatible with the GPLv3 (not with the GPLv2). Either way GNUbase credits the FreeType Project here, and in the About dialog once there is one, as the FreeType License asks.
- **SIL Open Font License 1.1** is for fonts. It explicitly allows fonts to be "bundled, embedded, redistributed and/or sold with any software". GNUbase's rules already allow fonts under this license (CLAUDE.md, "Platforms and dependencies").

Binary releases must include the copyright notices and license texts of the MIT, ISC, BSD-3-Clause, FreeType License and SIL Open Font License components, and their documentation must credit the FreeType Project and carry FAAD2's message, "Code from FAAD2 is copyright (c) Nero AG, www.nero.com" (in the About dialog once there is one). zlib and BSL-1.0 only require them in source distributions, and the Unlicense and MIT-0 components need none, but shipping them too costs nothing.

## Not part of GNUbase

- **System libraries:** SDL uses the operating system's audio, graphics and input libraries (for example ALSA, PulseAudio, PipeWire, X11 and Wayland on Linux). On Linux, GNUbase links libdbus (AFL-2.1 or GPL-2.0-or-later) to ask rtkit for real-time priority. For plug-in editors on Linux, the plug-in host process loads the system's libX11, libXcomposite, libXi and libwayland-client (MIT and similar licenses); wayland-scanner generates its code for the Wayland protocols from their descriptions in `ext/SDL/wayland-protocols` (MIT). They come with the operating system and are not shipped with GNUbase.
- **Build and CI tools:** CMake, Ninja, compilers, clang-format, clang-tidy, ccache and Git LFS are used to build and check GNUbase, not included in it.
- **Shader compilers:** SDL_shadercross, with DXC and SPIRV-Cross, compiles the shaders of RmlUi's SDL_GPU renderer when one changes ([render-backend.md](render-backend.md#effects-in-sdl_gpu-285)). Only their output, the compiled shaders in RmlUi's `ShadersCompiledSPV.h`, is in the repository.

## Planned

CLAUDE.md plans these components. Check the license of the exact release when one is added, and move it to the table above.

| Component | Used for | License |
|---|---|---|
| Lua 5.4 | scripting, UI scripts through RmlUi's Lua plugin | MIT |
