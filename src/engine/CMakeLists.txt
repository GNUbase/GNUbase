# SPDX-License-Identifier: GPL-3.0-or-later
# The single-file decoders in ext/, compiled once as third-party code: without GNUbase's warnings or clang-tidy.
# Their configuration is part of the interface, so that every file that includes their headers sees the same
# declarations: dr_libs without its stdio functions (see decoders.c), so a call to one of them fails to compile.
add_library(gnubase-decoders STATIC audiofile/decoders.c)
target_include_directories(gnubase-decoders SYSTEM PUBLIC ${PROJECT_SOURCE_DIR}/ext/dr_libs)
target_compile_definitions(gnubase-decoders PUBLIC
	DR_FLAC_NO_STDIO
	DR_MP3_NO_STDIO
	DR_WAV_NO_STDIO)

# FAAD2 (GPL-2.0-or-later) decodes AAC for audiofile/aacreader.cpp, with its default float build (not the fixed-point or DRM
# ones); the MP4 and ADTS parsing is GNUbase's own. Third-party code, without GNUbase's warnings and clang-tidy checks.
set(faad2 ${PROJECT_SOURCE_DIR}/ext/faad2)
add_library(gnubase-faad2 STATIC
	${faad2}/libfaad/bits.c
	${faad2}/libfaad/cfft.c
	${faad2}/libfaad/common.c
	${faad2}/libfaad/decoder.c
	${faad2}/libfaad/drc.c
	${faad2}/libfaad/drm_dec.c
	${faad2}/libfaad/error.c
	${faad2}/libfaad/filtbank.c
	${faad2}/libfaad/hcr.c
	${faad2}/libfaad/huffman.c
	${faad2}/libfaad/ic_predict.c
	${faad2}/libfaad/is.c
	${faad2}/libfaad/lt_predict.c
	${faad2}/libfaad/mdct.c
	${faad2}/libfaad/mp4.c
	${faad2}/libfaad/ms.c
	${faad2}/libfaad/output.c
	${faad2}/libfaad/pns.c
	${faad2}/libfaad/ps_dec.c
	${faad2}/libfaad/ps_syntax.c
	${faad2}/libfaad/pulse.c
	${faad2}/libfaad/rvlc.c
	${faad2}/libfaad/sbr_dct.c
	${faad2}/libfaad/sbr_dec.c
	${faad2}/libfaad/sbr_e_nf.c
	${faad2}/libfaad/sbr_fbt.c
	${faad2}/libfaad/sbr_hfadj.c
	${faad2}/libfaad/sbr_hfgen.c
	${faad2}/libfaad/sbr_huff.c
	${faad2}/libfaad/sbr_qmf.c
	${faad2}/libfaad/sbr_syntax.c
	${faad2}/libfaad/sbr_tf_grid.c
	${faad2}/libfaad/specrec.c
	${faad2}/libfaad/ssr.c
	${faad2}/libfaad/ssr_fb.c
	${faad2}/libfaad/ssr_ipqf.c
	${faad2}/libfaad/syntax.c
	${faad2}/libfaad/tns.c
)
target_include_directories(gnubase-faad2 PRIVATE ${faad2}/libfaad)
target_include_directories(gnubase-faad2 SYSTEM PUBLIC ${faad2}/include)
target_compile_definitions(gnubase-faad2 PRIVATE
	APPLY_DRC
	HAVE_INTTYPES_H=1
	HAVE_LRINTF=1
	HAVE_MEMCPY=1
	HAVE_STRING_H=1
	HAVE_STRINGS_H=1
	HAVE_SYS_STAT_H=1
	HAVE_SYS_TYPES_H=1
	PACKAGE_VERSION="2.11.4")
if(UNIX)
	target_link_libraries(gnubase-faad2 PUBLIC m)
endif()
if(NOT MSVC)
	# As GNUbase's own code, see gnubase_target_defaults: no fused multiply-adds, so every platform decodes the same
	# samples (a project renders bit-identically everywhere).
	target_compile_options(gnubase-faad2 PRIVATE -ffp-contract=off)
endif()

# VelociLoops (public domain) reads REX loops for audiofile/rexfile.cpp (#479). Third-party code, as above.
set(velociloops ${PROJECT_SOURCE_DIR}/ext/velociloops)
add_library(gnubase-velociloops STATIC ${velociloops}/src/velociloops.cpp)
target_include_directories(gnubase-velociloops SYSTEM PUBLIC ${velociloops}/include)
target_compile_features(gnubase-velociloops PRIVATE cxx_std_17)
if(NOT MSVC)
	target_compile_options(gnubase-velociloops PRIVATE -ffp-contract=off)
endif()

# libvorbis (BSD-3-Clause) with libogg reads and writes Ogg Vorbis files, and LAME (LGPL-2.0-or-later) writes MP3 files
# (#2412). Third-party code, without GNUbase's warnings and clang-tidy checks. LAME is plain C here, without its
# assembler, SSE and decoder parts; what its configure script finds out is given below.
set(vorbis ${PROJECT_SOURCE_DIR}/ext/vorbis)
set(ogg ${PROJECT_SOURCE_DIR}/ext/ogg)
# For 5.1, libvorbis's encoder sets up the LFE channel's residue once per block size, both in the same place, and leaks
# the first one. The build compiles a copy of the file that frees it (docs/dependencies.md).
set(vorbisResidue "  vorbis_info_residue0 *r=ci->residue_param[number]=\n")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${vorbis}/lib/vorbisenc.c)
file(READ ${vorbis}/lib/vorbisenc.c source)
string(REPLACE "\r\n" "\n" source "${source}") # Git may check text files out with CRLF line endings
string(REPLACE "${vorbisResidue}" "  _ogg_free(ci->residue_param[number]);\n${vorbisResidue}" patched "${source}")
if(patched STREQUAL source)
	message(FATAL_ERROR "The fix for the residue leak no longer applies to ${vorbis}/lib/vorbisenc.c")
endif()
file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/vorbis/vorbisenc.c CONTENT "${patched}")
add_library(gnubase-vorbis STATIC
	${ogg}/src/bitwise.c
	${ogg}/src/framing.c
	${vorbis}/lib/analysis.c
	${vorbis}/lib/bitrate.c
	${vorbis}/lib/block.c
	${vorbis}/lib/codebook.c
	${vorbis}/lib/envelope.c
	${vorbis}/lib/floor0.c
	${vorbis}/lib/floor1.c
	${vorbis}/lib/info.c
	${vorbis}/lib/lookup.c
	${vorbis}/lib/lpc.c
	${vorbis}/lib/lsp.c
	${vorbis}/lib/mapping0.c
	${vorbis}/lib/mdct.c
	${vorbis}/lib/psy.c
	${vorbis}/lib/registry.c
	${vorbis}/lib/res0.c
	${vorbis}/lib/sharedbook.c
	${vorbis}/lib/smallft.c
	${vorbis}/lib/synthesis.c
	${vorbis}/lib/vorbisfile.c
	${vorbis}/lib/window.c
	${CMAKE_CURRENT_BINARY_DIR}/vorbis/vorbisenc.c
)
# libogg's fixed-size integer types, which its build generates (Windows and macOS don't use the file).
set(INCLUDE_INTTYPES_H 1)
set(INCLUDE_STDINT_H 1)
set(INCLUDE_SYS_TYPES_H 1)
foreach(size 16 32 64)
	set(SIZE${size} int${size}_t)
	set(USIZE${size} uint${size}_t)
endforeach()
configure_file(${ogg}/include/ogg/config_types.h.in ${CMAKE_CURRENT_BINARY_DIR}/ogg/ogg/config_types.h @ONLY)
target_include_directories(gnubase-vorbis PRIVATE ${vorbis}/lib)
target_include_directories(gnubase-vorbis SYSTEM PUBLIC ${ogg}/include ${vorbis}/include ${CMAKE_CURRENT_BINARY_DIR}/ogg)

set(lame ${PROJECT_SOURCE_DIR}/ext/lame)
add_library(gnubase-lame STATIC
	${lame}/libmp3lame/VbrTag.c
	${lame}/libmp3lame/bitstream.c
	${lame}/libmp3lame/encoder.c
	${lame}/libmp3lame/fft.c
	${lame}/libmp3lame/gain_analysis.c
	${lame}/libmp3lame/id3tag.c
	${lame}/libmp3lame/lame.c
	${lame}/libmp3lame/newmdct.c
	${lame}/libmp3lame/presets.c
	${lame}/libmp3lame/psymodel.c
	${lame}/libmp3lame/quantize.c
	${lame}/libmp3lame/quantize_pvt.c
	${lame}/libmp3lame/reservoir.c
	${lame}/libmp3lame/set_get.c
	${lame}/libmp3lame/tables.c
	${lame}/libmp3lame/takehiro.c
	${lame}/libmp3lame/util.c
	${lame}/libmp3lame/vbrquantize.c
	${lame}/libmp3lame/version.c
)
target_include_directories(gnubase-lame PRIVATE ${lame}/libmp3lame)
target_include_directories(gnubase-lame SYSTEM PUBLIC ${lame}/include)
target_compile_definitions(gnubase-lame PRIVATE
	HAVE_ERRNO_H
	HAVE_FCNTL_H
	HAVE_INTTYPES_H
	HAVE_STDINT_H
	STDC_HEADERS
	USE_FAST_LOG
	ieee754_float32_t=float)
foreach(encoder gnubase-vorbis gnubase-lame)
	if(UNIX)
		target_link_libraries(${encoder} PUBLIC m)
	endif()
	if(NOT MSVC)
		target_compile_options(${encoder} PRIVATE -ffp-contract=off) # as FAAD2: every platform writes the same file
	endif()
endforeach()

find_package(Threads REQUIRED)

# r8brain-free-src for sample-rate conversion, with its built-in FFT, and the one file that includes it: third-party
# code as well, so r8brain's headers stay out of GNUbase's warnings and clang-tidy checks.
add_library(gnubase-r8brain STATIC ${PROJECT_SOURCE_DIR}/ext/r8brain/r8bbase.cpp audiofile/r8brain.cpp audiofile/r8brain.h)
target_include_directories(gnubase-r8brain SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/ext/r8brain)
target_include_directories(gnubase-r8brain PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(gnubase-r8brain PUBLIC Threads::Threads)

# Rubber Band Library for time-stretching and pitch-shifting (docs/time-stretch.md): its single-file build, configured
# the same on every platform (built-in FFT and resampler, no threads, no timing), so every platform runs the same code.
# Third-party code, without GNUbase's warnings and clang-tidy checks; only dsp/timestretch.cpp includes it.
# GNUbase's changes, which make real-time mode allocate nothing when the ratio or pitch changes and a reset complete,
# are one patch: ext/patches/rubberband.patch. Git applies it to a copy of the sources in the build folder whenever the
# patch or a file it changes is new. ponytail: carry the changes in a GNUbase fork like SDL and RmlUi (or upstream),
# then build ext/rubberband directly and drop this.
find_package(Git REQUIRED)
set(rubberband ${PROJECT_SOURCE_DIR}/ext/rubberband)
set(rubberbandPatch ${PROJECT_SOURCE_DIR}/ext/patches/rubberband.patch)
set(rubberbandPatched ${CMAKE_CURRENT_BINARY_DIR}/rubberband)
file(READ ${rubberbandPatch} patch)
string(REPLACE "\r\n" "\n" patch "${patch}") # Git may check text files out with CRLF line endings
string(REGEX MATCHALL "\n\\+\\+\\+ b/[^\n]+" patchedFiles "${patch}")
list(TRANSFORM patchedFiles REPLACE "^\n\\+\\+\\+ b/" "")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${rubberbandPatch})
set(patchStamp "${patch}")
foreach(file IN LISTS patchedFiles)
	set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${rubberband}/${file})
	file(SHA256 ${rubberband}/${file} hash)
	string(APPEND patchStamp "${file} ${hash}\n")
endforeach()
string(SHA256 patchStamp "${patchStamp}")
set(appliedStamp "")
if(EXISTS ${rubberbandPatched}/patch.stamp)
	file(READ ${rubberbandPatched}/patch.stamp appliedStamp)
endif()
if(NOT appliedStamp STREQUAL patchStamp)
	file(REMOVE_RECURSE ${rubberbandPatched})
	file(COPY ${rubberband}/rubberband ${rubberband}/single ${rubberband}/src DESTINATION ${rubberbandPatched})
	foreach(file IN LISTS patchedFiles) # the patch has LF line endings
		file(READ ${rubberbandPatched}/${file} source)
		string(REPLACE "\r\n" "\n" source "${source}")
		file(WRITE ${rubberbandPatched}/${file} "${source}")
	endforeach()
	file(WRITE ${rubberbandPatched}/rubberband.patch "${patch}")
	# Outside a repository, as the build folder may be inside GNUbase's: Git would skip paths outside the current one.
	execute_process(COMMAND ${CMAKE_COMMAND} -E env GIT_CEILING_DIRECTORIES=${CMAKE_CURRENT_BINARY_DIR}
		${GIT_EXECUTABLE} apply --verbose --whitespace=nowarn rubberband.patch
		WORKING_DIRECTORY ${rubberbandPatched} RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
	if(NOT result EQUAL 0 OR error MATCHES "Skipped" OR NOT error MATCHES "Applied patch")
		message(FATAL_ERROR "ext/patches/rubberband.patch no longer applies to ${rubberband}: ${output}${error}")
	endif()
	file(WRITE ${rubberbandPatched}/patch.stamp "${patchStamp}")
endif()
add_library(gnubase-rubberband STATIC ${rubberbandPatched}/single/RubberBandSingle.cpp)
target_include_directories(gnubase-rubberband SYSTEM PUBLIC ${rubberbandPatched})
target_include_directories(gnubase-rubberband SYSTEM PRIVATE ${rubberbandPatched}/src/common)
target_compile_definitions(gnubase-rubberband PRIVATE ALREADY_CONFIGURED USE_BUILTIN_FFT USE_BQRESAMPLER NO_TIMING
	NO_THREADING NO_THREAD_CHECKS $<$<CXX_COMPILER_ID:MSVC>:__MSVC__ NOMINMAX _USE_MATH_DEFINES>
	$<$<PLATFORM_ID:Darwin>:LACK_SINCOS>) # macOS's C library has no sincos; Rubber Band's own build sets this too
if(NOT MSVC)
	target_compile_options(gnubase-rubberband PRIVATE -ffp-contract=off) # as GNUbase's own code, see gnubase_target_defaults
endif()
# Rubber Band asks std::atomic<double> whether it is lock-free, which needs libatomic with clang on Linux; the same
# check as in Rubber Band's own build.
include(CheckCXXSourceCompiles)
set(atomicCheck "#include <atomic>
int main() { std::atomic<int> i; std::atomic<double> d; return int(i.is_lock_free() && d.is_lock_free()); }")
check_cxx_source_compiles("${atomicCheck}" GNUBASE_ATOMIC_WITHOUT_LIBATOMIC)
if(NOT GNUBASE_ATOMIC_WITHOUT_LIBATOMIC)
	set(CMAKE_REQUIRED_LIBRARIES atomic)
	check_cxx_source_compiles("${atomicCheck}" GNUBASE_ATOMIC_WITH_LIBATOMIC)
	unset(CMAKE_REQUIRED_LIBRARIES)
	if(NOT GNUBASE_ATOMIC_WITH_LIBATOMIC)
		message(FATAL_ERROR "std::atomic<double> needs libatomic, which was not found")
	endif()
	target_link_libraries(gnubase-rubberband PUBLIC atomic)
endif()

# Audio files, apart from the rest of the engine for the plugin host, whose random-access plugins read them too
# (docs/features/extensions.md).
add_library(gnubase-audiofile STATIC
	audiofile/aacchannels.cpp audiofile/aacchannels.h
	audiofile/aacreader.cpp
	audiofile/audiofile.h
	audiofile/diskstream.cpp audiofile/diskstream.h
	audiofile/file.cpp audiofile/file.h
	audiofile/moviecontainer.h
	audiofile/movieexport.cpp
	audiofile/movieexport.h
	audiofile/moviereader.cpp
	audiofile/moviereader.h
	audiofile/reader.cpp
	audiofile/resampler.cpp audiofile/resampler.h
	audiofile/rexfile.cpp
	audiofile/rexfile.h
	audiofile/videoinfo.cpp audiofile/videoinfo.h
	audiofile/writer.cpp)
target_include_directories(gnubase-audiofile PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(gnubase-audiofile PUBLIC gnubase-platform PRIVATE gnubase-decoders gnubase-faad2 gnubase-lame
	gnubase-r8brain gnubase-velociloops gnubase-vorbis FLAC::FLAC)
gnubase_target_defaults(gnubase-audiofile)

add_library(gnubase-engine STATIC
	aaf/aaf.cpp aaf/aaf.h
	aaf/aafdefinitions.h
	aaf/aafwriter.cpp aaf/aafwriter.h
	aaf/cfb.cpp aaf/cfb.h
	aaf/cfbwriter.cpp aaf/cfbwriter.h
	analysis/analysis.cpp analysis/analysis.h
	analysis/fft.h
	analysis/onsets.cpp analysis/onsets.h
	analysis/pitch.cpp analysis/pitch.h
	analysis/statistics.cpp analysis/statistics.h
	analysis/tempodetect.cpp analysis/tempodetect.h
	audio/admdocument.cpp audio/admdocument.h
	audio/admexport.cpp
	audio/analysiscommands.cpp
	audio/arranger.cpp audio/arranger.h
	audio/audioengine.cpp audio/audioengine.h
	audio/audition.cpp audio/audition.h
	audio/automation.cpp audio/automation.h
	audio/controlroom.cpp audio/controlroom.h
	audio/cuedchase.cpp audio/cuedchase.h
	audio/downmix.cpp audio/downmix.h
	audio/eqresponse.h
	audio/exportqueue.cpp
	audio/extensionpreview.cpp audio/extensionpreview.h
	audio/externaleffects.cpp audio/externaleffects.h
	audio/externalinstruments.cpp audio/externalinstruments.h
	audio/fades.cpp audio/fades.h
	audio/hardwarerender.cpp audio/hardwarerender.h
	audio/headtracking.cpp audio/headtracking.h
	audio/heardagain.h
	audio/hrtf.cpp audio/hrtf.h
	audio/linksession.cpp audio/linksession.h
	audio/linksync.cpp audio/linksync.h
	audio/ltcreader.cpp audio/ltcreader.h
	audio/metercommands.cpp
	audio/meters.cpp audio/meters.h
	audio/midifilter.cpp audio/midifilter.h
	audio/midiports.cpp audio/midiports.h
	audio/midiportsdevices.cpp
	audio/miditap.cpp audio/miditap.h
	audio/mixdown.cpp
	audio/mixdown.h
	audio/mixdownchunks.cpp
	audio/mixdownchunks.h
	audio/mixdownfiles.h
	audio/modulation.cpp audio/modulation.h
	audio/performance.cpp audio/performance.h
	audio/playback.cpp audio/playback.h
	audio/prefetching.cpp
	audio/preview.cpp audio/preview.h
	audio/recorder.cpp audio/recorder.h
	audio/sampleloader.cpp audio/sampleloader.h
	audio/sequencer.cpp audio/sequencer.h
	audio/stripsections.cpp audio/stripsections.h
	audio/syncinput.cpp audio/syncinput.h
	audio/syncoutput.cpp audio/syncoutput.h
	audio/transport.cpp audio/transport.h
	audio/transporthistory.h
	audio/transportjumps.h
	audio/videoexport.cpp
	audio/warploader.cpp audio/warploader.h
	automationstamp.h
	clock.cpp clock.h
	controllerautomation.h
	dawproject/dawproject.cpp dawproject/dawproject.h
	dawproject/noteexpressions.cpp dawproject/noteexpressions.h
	document/aafcommands.cpp
	document/admstructure.cpp document/admstructure.h
	document/arranger.cpp
	document/audiofilecommands.cpp
	document/audiofunctions.cpp document/audiofunctions.h
	document/audioquantize.cpp document/audioquantize.h
	document/automationtrim.cpp document/automationtrim.h
	document/automationvalues.cpp
	document/automationwrite.cpp document/automationwrite.h
	document/bounce.cpp document/bounce.h
	document/channelformat.cpp document/channelformat.h
	document/channelsettings.cpp document/channelsettings.h
	document/chordpads.cpp document/chordpads.h
	document/chordtrack.cpp document/chordtrack.h
	document/clipframes.cpp document/clipframes.h
	document/document.cpp document/document.h
	document/drumtrack.cpp document/drumtrack.h
	document/editors.cpp document/editors.h
	document/editorsettings.h
	document/eventedits.cpp
	document/exportqueue.cpp
	document/exportqueue.h
	document/extensions.cpp document/extensions.h
	document/fadeedits.cpp
	document/folderparts.cpp document/folderparts.h
	document/formatconverter.cpp document/formatconverter.h
	document/harmonyvoices.cpp document/harmonyvoices.h
	document/history.cpp document/history.h
	document/hitpoints.cpp document/hitpoints.h
	document/joystick.cpp document/joystick.h
	document/lanes.cpp document/lanes.h
	document/latencycommands.cpp document/latencycommands.h
	document/layered.cpp document/layered.h
	document/linkgroups.cpp document/linkgroups.h
	document/markers.cpp
	document/midiedits.cpp
	document/midifader.h
	document/midifilecommands.cpp
	document/mixdownresult.cpp document/mixdownresult.h
	document/mixerfunctions.cpp document/mixerfunctions.h
	document/mixersnapshots.cpp document/mixersnapshots.h
	document/mixerviews.cpp document/mixerviews.h
	document/modulators.cpp document/modulators.h
	document/multichannel.cpp document/multichannel.h
	document/nudge.cpp document/nudge.h
	document/offlineprocessing.cpp document/offlineprocessing.h
	document/omfcommands.cpp document/omfcommands.h
	document/parameters.cpp
	document/performancecommands.cpp document/performancecommands.h
	document/pitchsegments.cpp document/pitchsegments.h
	document/pool.cpp
	document/poolfiles.cpp
	document/projectfiles.cpp
	document/slotcommands.cpp
	document/projectmodel.cpp document/projectmodel.h
	document/projectrules.cpp document/projectrules.h
	document/recording.cpp
	document/renderinplace.cpp document/renderinplace.h
	document/rendersnapshot.cpp document/rendersnapshot.h
	document/sampleeditor.cpp document/sampleeditor.h
	document/samplertrack.cpp document/samplertrack.h
	document/serialize.cpp document/serialize.h
	document/signature.cpp
	document/snap.cpp document/snap.h
	document/stripparameters.cpp document/stripparameters.h
	document/strippresets.cpp document/strippresets.h
	document/surroundpan.cpp document/surroundpan.h
	document/tempo.cpp
	document/timewarp.cpp document/timewarp.h
	document/trackextensions.cpp
	document/trackpresets.cpp document/trackpresets.h
	document/trackversions.cpp document/trackversions.h
	document/trackvisibility.cpp document/trackvisibility.h
	document/transpose.cpp
	document/videotrack.cpp
	document/videotrack.h
	document/volumecurves.cpp document/volumecurves.h
	document/volumescale.cpp document/volumescale.h
	document/warp.cpp document/warp.h
	document/workspaces.cpp document/workspaces.h
	dsp/biquad.cpp dsp/biquad.h
	dsp/chains.cpp dsp/chains.h
	dsp/delay.cpp dsp/delay.h
	dsp/dither.cpp dsp/dither.h
	dsp/dsp.h
	dsp/dynamics.cpp dsp/dynamics.h
	dsp/equalizer.cpp dsp/equalizer.h
	dsp/reverb.cpp dsp/reverb.h
	dsp/spectralstretch.cpp dsp/spectralstretch.h
	dsp/stripmodules.cpp dsp/stripmodules.h
	dsp/timestretch.cpp dsp/timestretch.h
	dsp/warp.cpp dsp/warp.h
	engine.cpp engine.h
	graph/events.h
	graph/graph.cpp graph/graph.h
	graph/prefetch.cpp graph/prefetch.h
	graph/processor.h
	jobs/jobs.cpp jobs/jobs.h
	media/audiocd.cpp media/audiocd.h
	media/backup.cpp media/backup.h
	media/diskspace.cpp media/diskspace.h
	media/medialibrary.cpp media/medialibrary.h
	media/png.cpp media/png.h
	media/video.cpp media/video.h
	media/videostream.cpp media/videostream.h
	metronome/clicks.h
	metronome/metronome.cpp metronome/metronome.h
	metronome/metronomecommands.cpp metronome/metronomecommands.h
	metronome/metronomesettings.cpp metronome/metronomesettings.h
	metronome/patternlibrary.cpp
	metronome/patternlibrary.h
	midi/articulationmaps.cpp midi/articulationmaps.h
	midi/chords.cpp midi/chords.h
	midi/controllerlanes.cpp midi/controllerlanes.h
	midi/controllernames.cpp midi/controllernames.h
	midi/controllersurfaces.cpp midi/controllersurfaces.h
	midi/devicebitmaps.cpp midi/devicebitmaps.h
	midi/deviceparameters.cpp midi/deviceparameters.h
	midi/devices.cpp midi/devices.h
	midi/drummaps.cpp midi/drummaps.h
	midi/drumscore.cpp midi/drumscore.h
	midi/dynamics.cpp midi/dynamics.h
	midi/effects.h
	midi/expressionevent.h
	midi/functioncommands.cpp midi/functioncommands.h
	midi/functions.cpp midi/functions.h
	midi/genericremote.cpp midi/genericremote.h
	midi/harmony.cpp midi/harmony.h
	midi/hermode.cpp midi/hermode.h
	midi/logical.cpp midi/logical.h
	midi/mackiecontrol.cpp midi/mackiecontrol.h
	midi/mackiesurface.cpp midi/mackiesurface.h
	midi/logicalcommands.cpp midi/logicalcommands.h
	midi/midivalues.cpp midi/midivalues.h
	midi/modifiers.cpp midi/modifiers.h
	midi/mpeinput.cpp midi/mpeinput.h
	midi/mpeoutput.cpp midi/mpeoutput.h
	midi/noteclipboard.cpp midi/noteclipboard.h
	midi/padvoices.h
	midi/patterns.cpp midi/patterns.h
	midi/quantize.cpp midi/quantize.h
	midi/quantizecommands.cpp midi/quantizecommands.h
	midi/quantizesettings.cpp midi/quantizesettings.h
	midi/remotecontroleditor.cpp midi/remotecontroleditor.h
	midi/ruleposition.cpp midi/ruleposition.h
	midi/trackchannel.h
	midi/trackloop.cpp midi/trackloop.h
	midifile/midiconvert.cpp midifile/midiconvert.h
	midifile/smf.cpp midifile/smf.h
	omf/exchangeexport.h
	omf/omf.cpp omf/omf.h
	omf/omfwriter.cpp omf/omfwriter.h
	peaks/peakcache.cpp peaks/peakcache.h
	peaks/peaks.cpp peaks/peaks.h
	plugins/effectevents.cpp plugins/effectevents.h
	plugins/hostmanager.cpp plugins/hostmanager.h
	plugins/pluginbinary.cpp plugins/pluginbinary.h
	plugins/pluginmanager.cpp plugins/pluginmanager.h
	plugins/pluginscanner.cpp plugins/pluginscanner.h
	plugins/pluginslot.cpp plugins/pluginslot.h
	plugins/slotinstances.cpp plugins/slotinstances.h
	plugins/systemcomponents.cpp plugins/systemcomponents.h
	processors/ambisonics.cpp processors/ambisonics.h
	processors/builtin.cpp processors/builtin.h
	processors/builtinplugin.cpp processors/builtinplugin.h
	processors/drummachine.cpp processors/drummachine.h
	processors/effects.h
	processors/filters.cpp processors/filters.h
	processors/gainpan.cpp processors/gainpan.h
	processors/generators.cpp processors/generators.h
	processors/midieffects.cpp processors/midieffects.h
	processors/modulation.cpp processors/modulation.h
	processors/multieffect.cpp processors/multieffect.h
	processors/sampler.cpp processors/sampler.h
	processors/testsynth.cpp processors/testsynth.h
	rulepresets.h
	schema.cpp schema.h
	schematext.cpp schematext.h
	settings/profiles.cpp settings/profiles.h
	settings/store.cpp settings/store.h
	settings/usersettings.cpp settings/usersettings.h
	time/signaturemap.cpp time/signaturemap.h
	time/tempomap.cpp time/tempomap.h
	time/timecode.cpp time/timecode.h)
target_include_directories(gnubase-engine PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_compile_definitions(gnubase-engine PRIVATE GNUBASE_VERSION="${PROJECT_VERSION}"
	GNUBASE_SOURCE_RESOURCES_DIR="${PROJECT_SOURCE_DIR}/resources")
target_link_libraries(gnubase-engine PUBLIC gnubase-audiofile gnubase-platform gnubase-plugin gnubase-plugin-remote nlohmann_json::nlohmann_json PRIVATE ableton-link gnubase-rubberband pugixml::pugixml miniz $<$<PLATFORM_ID:Windows>:ws2_32>)
gnubase_target_defaults(gnubase-engine)
