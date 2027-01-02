# SPDX-License-Identifier: GPL-3.0-or-later
add_library(gnubase-testutils STATIC
	testutils/cocoaview.h
	testutils/commandholds.h
	testutils/cprfile.cpp testutils/cprfile.h
	testutils/fakeui.cpp testutils/fakeui.h
	testutils/goldenimage.cpp testutils/goldenimage.h
	testutils/heldcuethread.cpp testutils/heldcuethread.h
	testutils/heldjob.cpp testutils/heldjob.h
	testutils/layoutprobe.h
	testutils/library.h
	testutils/moviefiles.h
	testutils/pseudoaudit.h
	testutils/schemaguards.h
	testutils/singing.h
	testutils/slowframe.h
	testutils/stopandjoin.h
	testutils/tempfolder.cpp testutils/tempfolder.h
	testutils/testutils.cpp testutils/testutils.h
	testutils/ticks.h)
target_include_directories(gnubase-testutils PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(gnubase-testutils PUBLIC gnubase-ui)
target_link_libraries(gnubase-testutils PRIVATE Catch2::Catch2 miniz)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
	target_sources(gnubase-testutils PRIVATE
		testutils/fakertkit.cpp testutils/fakertkit.h)
	target_link_libraries(gnubase-testutils PRIVATE PkgConfig::DBUS)
endif()
target_compile_definitions(gnubase-testutils PRIVATE
	GNUBASE_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/golden"
	GNUBASE_TEST_OUTPUT_DIR="${CMAKE_CURRENT_BINARY_DIR}/output"
	$<$<CXX_COMPILER_ID:MSVC>:_CRT_SECURE_NO_WARNINGS>)
gnubase_target_defaults(gnubase-testutils)

# Tests, and the app they start, keep their user settings in the build, never in the user's own settings folder.
set(settingsEnvironment "GNUBASE_SETTINGS_DIR=${CMAKE_CURRENT_BINARY_DIR}/output/settings")

# One file per line, sorted, so that pull requests adding tests rarely touch the same lines.
add_executable(gnubase-tests
	aacreader_tests.cpp
	aafimport_tests.cpp
	accessibility_tests.cpp
	accessibilitytree_ui_tests.cpp
	addtrack_tests.cpp
	adm_tests.cpp
	adm_ui_tests.cpp
	analysis_tests.cpp
	app_tests.cpp
	appwindows_ui_tests.cpp
	arranger_tests.cpp
	arranger_ui_tests.cpp
	articulationmaps_tests.cpp
	articulationmaps_ui_tests.cpp
	articulationnames_tests.cpp
	audio_tests.cpp
	audiocd_ui_tests.cpp
	audioconnections_ui_tests.cpp
	audiofile_tests.cpp
	audiofunctions_tests.cpp
	audiofunctions_ui_tests.cpp
	audioimport_tests.cpp
	audiopart_tests.cpp
	audioparteditor_tests.cpp
	audioparteditor_ui_tests.cpp
	audioprocesses_ui_tests.cpp
	audioquantize_tests.cpp
	audioquantize_ui_tests.cpp
	automation_tests.cpp
	automationclipboard_tests.cpp
	automationtrim_tests.cpp
	automationpanel_ui_tests.cpp
	automationtracks_tests.cpp
	automationvalues_tests.cpp
	automationwrite_tests.cpp
	backup_tests.cpp
	bounce_tests.cpp
	bounce_ui_tests.cpp
	bus_tests.cpp
	busautomation_tests.cpp
	businserts_tests.cpp
	canvas_tests.cpp
	ccautomation_tests.cpp
	ccautomation_ui_tests.cpp
	channelformat_tests.cpp
	channellatency_tests.cpp
	channelsettings_tests.cpp
	channelstrip_tests.cpp
	chordpads_tests.cpp
	chordpads_ui_tests.cpp
	chordtrack_tests.cpp
	chordtrack_ui_tests.cpp
	clock_tests.cpp
	collectionmenu_tests.cpp
	color_tests.cpp
	comping_tests.cpp
	controllerlanes_tests.cpp
	controllerlanes_ui_tests.cpp
	controllernames_tests.cpp
	controllernames_ui_tests.cpp
	controllersurfaces_tests.cpp
	controlroom_tests.cpp
	controlroom_ui_tests.cpp
	converttracks_ui_tests.cpp
	coverage_tests.cpp
	cpr_tests.cpp
	cprimport_tests.cpp
	cuemixes_tests.cpp
	dawproject_expression_tests.cpp
	dawproject_tests.cpp
	debugreports.cpp
	delaycompensation_tests.cpp
	device_tests.cpp
	deviceparameters_tests.cpp
	docking_tests.cpp
	document_tests.cpp
	drumeditor_ui_tests.cpp
	drummachine_tests.cpp
	drummachine_ui_tests.cpp
	drummaps_tests.cpp
	editors_tests.cpp
	editortimeline_ui_tests.cpp
	effectchains_tests.cpp
	effects_tests.cpp
	emptytracks_tests.cpp
	engine_tests.cpp
	enginebinding_tests.cpp
	eventdisplay_tests.cpp
	eventedit_tests.cpp
	eventediting_tests.cpp
	eventgroups_tests.cpp
	eventslip_tests.cpp
	exportqueue_tests.cpp
	expressionchase_tests.cpp
	externaleffects_tests.cpp
	externalinstruments_tests.cpp
	fade_tests.cpp
	fades_ui_tests.cpp
	fileimport_tests.cpp
	files_tests.cpp
	foldermutesolo_ui_tests.cpp
	fonts_tests.cpp
	formatconverter_tests.cpp
	genericremote_tests.cpp
	graph_tests.cpp
	mackiecontrol_tests.cpp
	harmony_tests.cpp
	harmonyvoices_tests.cpp
	harmonyvoices_ui_tests.cpp
	headtracking_tests.cpp
	headtracking_ui_tests.cpp
	helppanel_tests.cpp
	history_tests.cpp
	historypanel_tests.cpp
	hitpoints_tests.cpp
	hitpoints_ui_tests.cpp
	inplaceeditor_tests.cpp
	inplaceeditor_ui_tests.cpp
	infoline_ui_tests.cpp
	inserts_ui_tests.cpp
	inspector_tests.cpp
	instrumenthosting_tests.cpp
	instrumentpresets_tests.cpp
	instrumentrack_ui_tests.cpp
	ipc_process_tests.cpp
	ipc_tests.cpp
	joystick_tests.cpp
	joystickinput_tests.cpp
	keycommands_tests.cpp
	keycommandsdialog_tests.cpp
	keyeditor_tests.cpp
	keyeditor_ui_tests.cpp
	keyeditormarkers_ui_tests.cpp
	latency_tests.cpp
	layered_tests.cpp
	layered_ui_tests.cpp
	link_tests.cpp
	linkgroups_tests.cpp
	listeditor_tests.cpp
	listeditor_ui_tests.cpp
	livereload_ui_tests.cpp
	lockrecord_tests.cpp
	localization_tests.cpp
	localizeddialogs_ui_tests.cpp
	locators_ui_tests.cpp
	log_tests.cpp
	logical_tests.cpp
	ltc_tests.cpp
	lyrics_tests.cpp
	mainmenu_tests.cpp
	machinecontrol_tests.cpp
	mappingassistant_ui_tests.cpp
	marker_tests.cpp
	markers_ui_tests.cpp
	markertrack_ui_tests.cpp
	mcp_tests.cpp
	mcpevents_tests.cpp
	mcptools_tests.cpp
	medialibrary_tests.cpp
	mediarack_ui_tests.cpp
	menubaralt_tests.cpp
	meter_tests.cpp
	meterpanel_tests.cpp
	metronome_tests.cpp
	metronome_ui_tests.cpp
	midi2_tests.cpp
	midi_tests.cpp
	mididevice_tests.cpp
	mididevices_ui_tests.cpp
	midiedit_tests.cpp
	midieditor_tests.cpp
	midieditorkeys_ui_tests.cpp
	midieffects_tests.cpp
	midifile_tests.cpp
	midifileimport_tests.cpp
	midifunctions_tests.cpp
	midifunctions_ui_tests.cpp
	midimodifiers_tests.cpp
	midioutput_tests.cpp
	midipatches_tests.cpp
	midirecording_tests.cpp
	midiremote_ui_tests.cpp
	midirules_ui_tests.cpp
	miditap_tests.cpp
	missingfiles_ui_tests.cpp
	missingports_ui_tests.cpp
	mixdown_tests.cpp
	mixdown_ui_tests.cpp
	mixer_tests.cpp
	mixercontrols_ui_tests.cpp
	mixerfunctions_tests.cpp
	mixerfunctions_ui_tests.cpp
	mixersnapshots_tests.cpp
	mixersnapshots_ui_tests.cpp
	mixerviews_tests.cpp
	mixerwindow_tests.cpp
	modulation_ui_tests.cpp
	modulationeffects_tests.cpp
	modulators_tests.cpp
	modulatorspanel_ui_tests.cpp
	monitoring_tests.cpp
	movieaudio_tests.cpp
	mpeinput_tests.cpp
	mpeoutput_tests.cpp
	multicore_tests.cpp
	noteconverter_tests.cpp
	noteexpression_tests.cpp
	noteexpression_ui_tests.cpp
	nudge_tests.cpp
	offlineprocessing_tests.cpp
	offlineprocessing_ui_tests.cpp
	onscreenkeyboard_tests.cpp
	parameter_tests.cpp
	parametercontrollers_tests.cpp
	patterneditor_ui_tests.cpp
	patterns_tests.cpp
	plugincommands_tests.cpp
	pluginmanager_tests.cpp
	pluginmanager_ui_tests.cpp
	pluginpresets_tests.cpp
	pluginproblems_tests.cpp
	pluginproblems_ui_tests.cpp
	pluginscan_tests.cpp
	pluginsettingsjobs_tests.cpp
	pluginslots_tests.cpp
	peaks_tests.cpp
	performance_tests.cpp
	performancemonitor_ui_tests.cpp
	pitchsegments_tests.cpp
	pitchsegments_ui_tests.cpp
	playback_tests.cpp
	plugin_api_tests.cpp
	pointers_ui_tests.cpp
	pool_tests.cpp
	poolpanel_tests.cpp
	preferences_tests.cpp
	prefetch_tests.cpp
	prefetchchains_tests.cpp
	prefetching_tests.cpp
	profiles_tests.cpp
	profiles_ui_tests.cpp
	processor_tests.cpp
	programstart_tests.cpp
	projectdialogs_ui_tests.cpp
	projectfiles_tests.cpp
	projectfolder_tests.cpp
	projectreset_ui_tests.cpp
	projectrules_tests.cpp
	projectrules_ui_tests.cpp
	projectsetup_tests.cpp
	punchpoints_ui_tests.cpp
	quantize_tests.cpp
	quantize_ui_tests.cpp
	queueclock_tests.cpp
	queuerender_tests.cpp
	rackinstrument_tests.cpp
	quickcontrols_tests.cpp
	quickcontrols_ui_tests.cpp
	rangeinfoline_ui_tests.cpp
	recording_tests.cpp
	remotecontroleditor_tests.cpp
	remotecontroleditor_ui_tests.cpp
	renderinplace_tests.cpp
	rexfile_tests.cpp
	rmlui_tests.cpp
	routing_tests.cpp
	rt_tests.cpp
	ruleeditor_ui_tests.cpp
	rulertracks_tests.cpp
	safemode_tests.cpp
	sampleeditor_tests.cpp
	sampleeditor_ui_tests.cpp
	sampler_tests.cpp
	sampler_ui_tests.cpp
	scripting_tests.cpp
	scripts_ui_tests.cpp
	sequencing_tests.cpp
	settings_tests.cpp
	settingswindow_ui_tests.cpp
	shell_tests.cpp
	sidechainroutes_tests.cpp
	signature_tests.cpp
	signaturetrack_ui_tests.cpp
	snap_tests.cpp
	statusline_tests.cpp
	stringtable_tests.cpp
	streaming_tests.cpp
	stripmodules_tests.cpp
	studiosetup_tests.cpp
	stylerules_tests.cpp
	surround_tests.cpp
	svg_tests.cpp
	syncinput_tests.cpp
	systemcomponents_tests.cpp
	syncsetup_ui_tests.cpp
	sysex_tests.cpp
	tempo_tests.cpp
	tempocontrols_ui_tests.cpp
	tempoaccuracy_tests.cpp
	tempodetection_tests.cpp
	tempoeditor_ui_tests.cpp
	tempotrack_ui_tests.cpp
	testing_tests.cpp
	testrun_tempfolder.cpp
	testutils_tests.cpp
	text_tests.cpp
	theme_tests.cpp
	time_tests.cpp
	timeformat_tests.cpp
	timestretch_tests.cpp
	timewarp_tests.cpp
	timewarp_ui_tests.cpp
	trackdelay_tests.cpp
	tracklayout_tests.cpp
	tracklist_tests.cpp
	tracklock_tests.cpp
	trackloop_tests.cpp
	trackmeters_ui_tests.cpp
	trackpresets_tests.cpp
	trackselection_ui_tests.cpp
	trackversions_tests.cpp
	trackversions_ui_tests.cpp
	trackvisibility_tests.cpp
	trackvisibility_ui_tests.cpp
	transport_tests.cpp
	transportbar_tests.cpp
	transportstate_tests.cpp
	transpose_tests.cpp
	transpose_ui_tests.cpp
	uiapp.cpp
	uiapp.h
	uiapp_tests.cpp
	uifit_ui_tests.cpp
	uiscripts_tests.cpp
	uisettings_tests.cpp
	uithemes_tests.cpp
	uitools_tests.cpp
	videoexport_tests.cpp
	videotrack_tests.cpp
	videotrack_ui_tests.cpp
	volumecurve_tests.cpp
	warp_tests.cpp
	widgets_tests.cpp
	window_tests.cpp
	windowloops_tests.cpp
	workspaces_tests.cpp
	workspaces_ui_tests.cpp)
target_link_libraries(gnubase-tests PRIVATE
	Catch2::Catch2WithMain
	cpp-httplib
	gnubase-app
	gnubase-app-ui
	gnubase-decoders
	gnubase-engine
	gnubase-ipc
	gnubase-mcp
	gnubase-plugin
	gnubase-pluginhost-core
	gnubase-scripting
	gnubase-testutils
	pugixml::pugixml)

if(APPLE)
	target_sources(gnubase-tests PRIVATE
		coreaudiosettings_tests.cpp
		macmenubar_tests.mm
		macwindows_tests.mm
		windowloops_macos_tests.mm)
	set_source_files_properties(macmenubar_tests.mm macwindows_tests.mm windowloops_macos_tests.mm
		PROPERTIES COMPILE_OPTIONS -fobjc-arc)
	target_link_libraries(gnubase-tests PRIVATE
		"-framework Cocoa" "-framework CoreAudio" "-framework CoreFoundation")
endif()

# The UI's tests (#48, #49) use SDL directly.
target_link_libraries(gnubase-tests PRIVATE gnubase-ui SDL3::SDL3)
# The effects test (#285) draws the render spike's features document, with its waveform elements.
target_sources(gnubase-tests PRIVATE
	"${PROJECT_SOURCE_DIR}/spikes/render-backend/elements.cpp")
target_include_directories(gnubase-tests PRIVATE
	"${PROJECT_SOURCE_DIR}/spikes/render-backend")
target_compile_definitions(gnubase-tests PRIVATE
	GNUBASE_SPIKE_DOCUMENTS="${PROJECT_SOURCE_DIR}/spikes/render-backend/documents")

# IPC tests run a helper process that plays a plugin host (tests/ipcpeer.cpp).
add_executable(gnubase-ipcpeer ipcpeer.cpp)
target_link_libraries(gnubase-ipcpeer PRIVATE gnubase-ipc)
gnubase_target_defaults(gnubase-ipcpeer)
target_compile_definitions(gnubase-tests PRIVATE GNUBASE_IPCPEER="$<TARGET_FILE:gnubase-ipcpeer>")
# The test of the test run's temp folder runs a test case of its own in a child process (tests/testrun_tempfolder.cpp).
target_compile_definitions(gnubase-tests PRIVATE GNUBASE_TESTS="$<TARGET_FILE:gnubase-tests>")
add_dependencies(gnubase-tests gnubase-ipcpeer)
# The test plugins and the loader tests that load them into the test process (plugins/README.md).
if(GNUBASE_TEST_PLUGINS)
	add_subdirectory(plugins)
	target_sources(gnubase-tests PRIVATE clap_plugin_tests.cpp vst3_plugin_tests.cpp)
	target_link_libraries(gnubase-tests PRIVATE clap-sdk vst3-sdk ${CMAKE_DL_LIBS})
	target_compile_definitions(gnubase-tests PRIVATE GNUBASE_TEST_PLUGINS_DIR="${GNUBASE_TEST_PLUGINS_DIR}")
	add_dependencies(gnubase-tests gnubase-test-plugins)
	# The VST3 adapter's tests and their plugin (vst3adapter/README.md).
	add_subdirectory(vst3adapter)
	target_sources(gnubase-tests PRIVATE
		vst3_adapter_tests.cpp
		vst3_contextmenu_tests.cpp
		vst3_editor_tests.cpp)
	target_link_libraries(gnubase-tests PRIVATE gnubase-pluginhost-vst3)
	target_compile_definitions(gnubase-tests PRIVATE GNUBASE_VST3_ADAPTERTEST="${GNUBASE_VST3_ADAPTERTEST}")
	add_dependencies(gnubase-tests gnubase-vst3-adaptertest)

	# Plugin hosting tests start the tests' plugin host: the shipped host's code plus the test format, which runs
	# the same test plugins (pluginhost/testformat.h). The shipped host has no test plugins.
	add_library(gnubase-testformat STATIC pluginhost/testformat.cpp pluginhost/testformat.h)
	target_include_directories(gnubase-testformat PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
	target_link_libraries(gnubase-testformat PUBLIC gnubase-pluginhost-core PRIVATE gnubase-test-plugins-static)
	if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
		find_package(X11 REQUIRED)
		target_link_libraries(gnubase-testformat PUBLIC X11::X11)
		target_link_libraries(gnubase-tests PRIVATE X11::Xtst)
	endif()
	gnubase_target_defaults(gnubase-testformat)
	add_executable(gnubase-testpluginhost pluginhost/main.cpp)
	target_link_libraries(gnubase-testpluginhost PRIVATE gnubase-testformat)
	gnubase_target_defaults(gnubase-testpluginhost)
	target_sources(gnubase-tests PRIVATE
		pluginhost_tests.cpp
		testutils/editorframe.cpp testutils/editorframe.h)
	target_sources(gnubase-tests PRIVATE pluginhostcounts_tests.cpp)
	# The bridges (cmake/bridges.cmake), with the shipped plugin host, next to which they are, and their test plugins.
	target_sources(gnubase-tests PRIVATE pluginbridge_tests.cpp)
	list(JOIN GNUBASE_BRIDGES "," bridges)
	set_property(SOURCE pluginbridge_tests.cpp PROPERTY COMPILE_DEFINITIONS
		"GNUBASE_BRIDGES=\"${bridges}\""
		"GNUBASE_BRIDGE_PLUGINS_DIR=\"${CMAKE_BINARY_DIR}/bridge-?/plugins/$<CONFIG>\""
		"GNUBASE_SHIPPED_PLUGINHOST=\"$<TARGET_FILE:gnubase-pluginhost>\"")
	foreach(bridge IN LISTS GNUBASE_BRIDGES)
		add_dependencies(gnubase-tests gnubase-bridge-${bridge})
	endforeach()
	if(WIN32)
		target_sources(gnubase-tests PRIVATE pluginhostdialogs_tests.cpp)
	endif()
	target_sources(gnubase-tests PRIVATE editorframes_tests.cpp)
	if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
		target_sources(gnubase-tests PRIVATE editorframesx11_tests.cpp)
	endif()
	# The plugin notice's window tests (#65) reload test plugins in the tests' plugin host, so they are left out
	# where the test plugins are, as in ui-macos.yml.
	target_sources(gnubase-tests PRIVATE pluginrecovery_ui_tests.cpp)
	target_sources(gnubase-tests PRIVATE pluginautomationnull_tests.cpp)
	target_sources(gnubase-tests PRIVATE pluginparameters_tests.cpp)
	target_sources(gnubase-tests PRIVATE pluginstates_tests.cpp)
	target_link_libraries(gnubase-tests PRIVATE gnubase-testformat)
	# The CLAP adapter's tests: the CLAP test plugins through it and through the test format.
	target_sources(gnubase-tests PRIVATE clap_adapter_tests.cpp)
	target_link_libraries(gnubase-tests PRIVATE gnubase-pluginhost-clap)
	target_sources(gnubase-tests PRIVATE randomaccess_tests.cpp)
	target_sources(gnubase-tests PRIVATE extensions_tests.cpp)
	target_sources(gnubase-tests PRIVATE extensions_ui_tests.cpp)
	# The FST adapter's tests: the FST test plugins and one that the test defines.
	target_sources(gnubase-tests PRIVATE fst_adapter_tests.cpp)
	target_link_libraries(gnubase-tests PRIVATE gnubase-pluginhost-fst)
	target_compile_definitions(gnubase-tests PRIVATE GNUBASE_PLUGINHOST="$<TARGET_FILE:gnubase-testpluginhost>")
	add_dependencies(gnubase-tests gnubase-testpluginhost gnubase-pluginhost)
	# The LV2 adapter's tests and their bundle (lv2adapter/README.md), where the plugin host has the adapter.
	if(TARGET gnubase-pluginhost-lv2)
		add_subdirectory(lv2adapter)
		target_sources(gnubase-tests PRIVATE lv2_adapter_tests.cpp)
		target_link_libraries(gnubase-tests PRIVATE gnubase-pluginhost-lv2)
		set_property(SOURCE editorframesx11_tests.cpp lv2_adapter_tests.cpp PROPERTY COMPILE_DEFINITIONS
			"GNUBASE_LV2_ADAPTERTEST=\"${GNUBASE_LV2_ADAPTERTEST}\"")
		add_dependencies(gnubase-tests gnubase-lv2-adaptertest)
	endif()
	# The Audio Unit adapter's tests, with the test plugins that are built as Audio Units, and the frames on macOS.
	if(APPLE)
		target_sources(gnubase-tests PRIVATE au_adapter_tests.mm)
		set_source_files_properties(au_adapter_tests.mm PROPERTIES COMPILE_OPTIONS -fobjc-arc COMPILE_DEFINITIONS
			"GNUBASE_SHIPPED_PLUGINHOST=\"$<TARGET_FILE:gnubase-pluginhost>\"")
		target_link_libraries(gnubase-tests PRIVATE gnubase-pluginhost-au "-framework AppKit")
	endif()
else()
	target_compile_definitions(gnubase-tests PRIVATE GNUBASE_NO_TEST_PLUGINS)
endif()
# Engine benchmarks (#212, #24): not a test, run by hand or by CI's benchmark job.
add_executable(gnubase-bench bench/bench.cpp)
target_link_libraries(gnubase-bench PRIVATE gnubase-engine)
gnubase_target_defaults(gnubase-bench)
if(GNUBASE_TEST_PLUGINS)
	target_compile_definitions(gnubase-bench PRIVATE GNUBASE_PLUGINHOST="$<TARGET_FILE:gnubase-testpluginhost>")
	target_link_libraries(gnubase-bench PRIVATE gnubase-testformat)
	add_dependencies(gnubase-bench gnubase-testpluginhost)
	target_compile_definitions(gnubase-tests PRIVATE GNUBASE_BENCH="$<TARGET_FILE:gnubase-bench>")
	add_dependencies(gnubase-tests gnubase-bench)
else()
	target_compile_definitions(gnubase-bench PRIVATE GNUBASE_NO_TEST_PLUGINS)
endif()
# The canvas benchmark (#55): needs a display and a GPU, so it's run by hand (docs/features/canvas.md).
add_executable(gnubase-canvas-bench bench/canvas_bench.cpp)
target_link_libraries(gnubase-canvas-bench PRIVATE gnubase-ui SDL3::SDL3)
target_compile_definitions(gnubase-canvas-bench PRIVATE GNUBASE_RESOURCES_DIR="${PROJECT_SOURCE_DIR}/resources")
gnubase_target_defaults(gnubase-canvas-bench)

# ThreadSanitizer defines its own operator new/delete, which the RT checker replaces; every other build runs it.
if(NOT GNUBASE_SANITIZERS MATCHES "thread")
	target_sources(gnubase-tests PRIVATE rtcheck_tests.cpp)
	target_link_libraries(gnubase-tests PRIVATE gnubase-rtcheck)
endif()
# Crash tests run a helper process that crashes. Sanitizers install their own crash handlers, so their builds skip it.
if(NOT GNUBASE_SANITIZERS)
	add_executable(gnubase-crashtest crashtest.cpp)
	target_link_libraries(gnubase-crashtest PRIVATE gnubase-platform)
	gnubase_target_defaults(gnubase-crashtest)
	target_sources(gnubase-tests PRIVATE crash_tests.cpp)
	target_compile_definitions(gnubase-tests PRIVATE GNUBASE_CRASHTEST="$<TARGET_FILE:gnubase-crashtest>")
	add_dependencies(gnubase-tests gnubase-crashtest)
	# The app itself, for end-to-end tests of headless mode.
	target_compile_definitions(gnubase-tests PRIVATE GNUBASE_APP="$<TARGET_FILE:gnubase>")
endif()

# Every tests/lua/*.lua is a ctest test that the app runs headless; its test cases use gnubase.test (the Lua API
# reference, docs/api-reference.md). They run in the source folder, so a failure names tests/lua/<file>.lua and the
# line. Sanitizer builds run them too, with the app built under the same sanitizers, so building gnubase-tests builds
# the app. As in gnubase-tests (testutils.cpp), the machine's installed plugins are never scanned and its MIDI ports
# never used.
add_dependencies(gnubase-tests gnubase)
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/output")
file(GLOB luaTests CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/lua/*.lua")
foreach(luaTest IN LISTS luaTests)
	file(RELATIVE_PATH script "${PROJECT_SOURCE_DIR}" "${luaTest}")
	add_test(NAME "${script}" COMMAND gnubase --headless --script "${script}" WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
	set_tests_properties("${script}" PROPERTIES LABELS "integration;lua" TIMEOUT 300 ENVIRONMENT
		"GNUBASE_GOLDEN_DIR=${CMAKE_CURRENT_SOURCE_DIR}/golden;GNUBASE_TEST_OUTPUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/output;GNUBASE_NO_STANDARD_PLUGIN_FOLDERS=1;GNUBASE_NO_SYSTEM_MIDI=1;${settingsEnvironment}")
endforeach()

# Every tests/lua/ui/*.lua is a UI test in Lua (#208), which gnubase-tests runs in the app's UI (tests/uiapp_tests.cpp),
# in the source folder like the other Lua tests. Catch2 exits with 4 when it skips the test: no SDL_GPU device.
file(GLOB luaUiTests CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/lua/ui/*.lua")
foreach(luaTest IN LISTS luaUiTests)
	file(RELATIVE_PATH script "${PROJECT_SOURCE_DIR}" "${luaTest}")
	add_test(NAME "${script}" COMMAND gnubase-tests "[lua-ui]" WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
	set_tests_properties("${script}" PROPERTIES LABELS "ui;lua" TIMEOUT 300 SKIP_RETURN_CODE 4 ENVIRONMENT
		"GNUBASE_LUA_UI_TEST=${script};${settingsEnvironment}")
endforeach()

target_compile_definitions(gnubase-tests PRIVATE GNUBASE_VERSION="${PROJECT_VERSION}"
	GNUBASE_GENERATED_DOCS_DIR="${PROJECT_BINARY_DIR}/docs"
	GNUBASE_RESOURCES_DIR="${PROJECT_SOURCE_DIR}/resources"
	$<$<CXX_COMPILER_ID:MSVC>:_CRT_SECURE_NO_WARNINGS>
	GNUBASE_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
if(WIN32)
	target_sources(gnubase-tests PRIVATE asio_tests.cpp devicecontract.h)
	target_include_directories(gnubase-tests SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/ext/asio/common)
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
	# The JACK tests load libjack to add a client with physical ports, as a sound card has them.
	find_package(PkgConfig REQUIRED)
	pkg_check_modules(JACK REQUIRED jack)
	target_include_directories(gnubase-tests SYSTEM PRIVATE ${JACK_INCLUDE_DIRS})
	target_link_libraries(gnubase-tests PRIVATE ${CMAKE_DL_LIBS})
	# The ALSA sequencer test makes a sequencer client of its own as a loopback.
	pkg_check_modules(ALSA REQUIRED IMPORTED_TARGET alsa)
	target_link_libraries(gnubase-tests PRIVATE PkgConfig::ALSA)
	# libjack without a server, as PipeWire's JACK layer and as jackd2's, for the JACK MIDI backend's port list (#2942).
	foreach(variant IN ITEMS pipewire jackd)
		add_library(gnubase-fakejack-${variant} MODULE fakejack.cpp)
		target_include_directories(gnubase-fakejack-${variant} SYSTEM PRIVATE ${JACK_INCLUDE_DIRS})
		set_target_properties(gnubase-fakejack-${variant} PROPERTIES CXX_VISIBILITY_PRESET default)
		gnubase_target_defaults(gnubase-fakejack-${variant})
		add_dependencies(gnubase-tests gnubase-fakejack-${variant})
	endforeach()
	target_compile_definitions(gnubase-fakejack-pipewire PRIVATE GNUBASE_FAKE_JACK_IS_PIPEWIRE)
	target_compile_definitions(gnubase-tests PRIVATE
		GNUBASE_FAKE_JACK_PIPEWIRE="$<TARGET_FILE:gnubase-fakejack-pipewire>"
		GNUBASE_FAKE_JACK_JACKD="$<TARGET_FILE:gnubase-fakejack-jackd>")
	# The Wayland tests' compositor. A shared library, since SDL has the client side of the same protocol: the names
	# that wayland-scanner gives both stay hidden in each.
	pkg_check_modules(WAYLAND_SERVER REQUIRED IMPORTED_TARGET wayland-server)
	find_program(GNUBASE_WAYLAND_SCANNER wayland-scanner REQUIRED)
	set(waylandDir "${CMAKE_CURRENT_BINARY_DIR}/wayland")
	file(MAKE_DIRECTORY "${waylandDir}")
	set(waylandSources "")
	# While configuring, since clang-tidy also runs on configured builds that build nothing (tools/tidy-changed.sh).
	foreach(protocol IN ITEMS xdg-decoration-unstable-v1 xdg-foreign-unstable-v2 xdg-shell)
		set(xml "${PROJECT_SOURCE_DIR}/ext/SDL/wayland-protocols/${protocol}.xml")
		set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${xml}")
		execute_process(
			COMMAND "${GNUBASE_WAYLAND_SCANNER}" server-header "${xml}" "${waylandDir}/${protocol}-server-protocol.h"
			COMMAND_ERROR_IS_FATAL ANY)
		execute_process(COMMAND "${GNUBASE_WAYLAND_SCANNER}" private-code "${xml}" "${waylandDir}/${protocol}-protocol.c"
			COMMAND_ERROR_IS_FATAL ANY)
		list(APPEND waylandSources "${waylandDir}/${protocol}-protocol.c"
			"${waylandDir}/${protocol}-server-protocol.h")
	endforeach()
	add_library(gnubase-testcompositor SHARED wayland/compositor.cpp wayland/compositor.h ${waylandSources})
	target_include_directories(gnubase-testcompositor PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
	target_include_directories(gnubase-testcompositor SYSTEM PRIVATE "${waylandDir}")
	target_link_libraries(gnubase-testcompositor PRIVATE PkgConfig::WAYLAND_SERVER)
	gnubase_target_defaults(gnubase-testcompositor)
	pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client)
	target_sources(gnubase-tests PRIVATE
		displaylost_tests.cpp
		testutils/environment.h
		testutils/xvfb.cpp
		testutils/xvfb.h
		wayland/kwin.cpp
		wayland_tests.cpp)
	if(GNUBASE_TEST_PLUGINS)
		target_sources(gnubase-tests PRIVATE editorframeswayland_tests.cpp)
	endif()
	target_link_libraries(gnubase-tests PRIVATE gnubase-testcompositor PkgConfig::WAYLAND_CLIENT)
endif()
# For jobs that run only some of the tests on a slow machine, such as macos-plugins.yml: the other files' tests are
# neither built nor known to ctest. After every target_sources above.
set(GNUBASE_TEST_FILES "" CACHE STRING
	"Regular expression: build only the *_tests files whose names match it into gnubase-tests (empty: all)")
if(GNUBASE_TEST_FILES)
	get_target_property(testSources gnubase-tests SOURCES)
	foreach(source IN LISTS testSources)
		get_filename_component(name "${source}" NAME)
		if(name MATCHES "_tests\\.(cpp|mm)$" AND NOT name MATCHES "${GNUBASE_TEST_FILES}")
			list(REMOVE_ITEM testSources "${source}")
		endif()
	endforeach()
	set_property(TARGET gnubase-tests PROPERTY SOURCES ${testSources})
endif()
gnubase_target_defaults(gnubase-tests) # also defines GNUBASE_SANITIZED in sanitizer builds, too slow for benchmarks

# Every TEST_CASE becomes a ctest test; its tags ([unit], [integration], [ui], [slow], [realtime], [jack],
# [benchmark]) become ctest labels. [benchmark] tests measure timings and run only on demand: ctest -L benchmark.
# PRE_TEST discovery lets cross-compiled builds (e.g. Windows ARM64 on x64) configure and build.
include(Catch)
# A test that hangs fails after five minutes instead of blocking the run; benchmarks, which measure timings, get half
# an hour. Tests tagged [realtime] must keep real-time deadlines on the wall clock, the [jack] tests share one jackd and
# check its cycle times, and benchmarks measure timings: all run alone when ctest runs tests in parallel (CI does).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
	# The PipeWire tests share one daemon, whose graph some of them change: they never run at the same time (#423).
	catch_discover_tests(gnubase-tests TEST_SPEC "~[pipewire]~[realtime]~[jack]~[benchmark]" DISCOVERY_MODE PRE_TEST ADD_TAGS_AS_LABELS PROPERTIES TIMEOUT 300 ENVIRONMENT "${settingsEnvironment}")
	catch_discover_tests(gnubase-tests TEST_SPEC "[pipewire]~[benchmark]" DISCOVERY_MODE PRE_TEST ADD_TAGS_AS_LABELS PROPERTIES TIMEOUT 300 RESOURCE_LOCK pipewire ENVIRONMENT "${settingsEnvironment}")
else()
	catch_discover_tests(gnubase-tests TEST_SPEC "~[realtime]~[jack]~[benchmark]" DISCOVERY_MODE PRE_TEST ADD_TAGS_AS_LABELS PROPERTIES TIMEOUT 300 ENVIRONMENT "${settingsEnvironment}")
endif()
catch_discover_tests(gnubase-tests TEST_SPEC "[realtime]~[benchmark],[jack]~[benchmark]" DISCOVERY_MODE PRE_TEST ADD_TAGS_AS_LABELS PROPERTIES TIMEOUT 300 RUN_SERIAL TRUE ENVIRONMENT "${settingsEnvironment}")
catch_discover_tests(gnubase-tests TEST_SPEC "[benchmark]" DISCOVERY_MODE PRE_TEST ADD_TAGS_AS_LABELS PROPERTIES TIMEOUT 1800 RUN_SERIAL TRUE ENVIRONMENT "${settingsEnvironment}")

# Shell tests for the scripts in tools/. They use the sh next to Git, which on Windows is the one Git runs hooks with
# (Git/bin, found from Git/cmd or Git/mingw64/bin).
find_package(Git REQUIRED)
get_filename_component(gitBinDir "${GIT_EXECUTABLE}" DIRECTORY)
find_program(GNUBASE_SH sh HINTS "${gitBinDir}/../bin" "${gitBinDir}/../../bin" REQUIRED)
function(gnubase_add_shell_test name script)
	add_test(NAME "${name}" COMMAND "${GNUBASE_SH}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/${script}" "${PROJECT_SOURCE_DIR}")
	set_tests_properties("${name}" PROPERTIES LABELS integration)
endfunction()
gnubase_add_shell_test("the clang-tidy cache reruns clang-tidy only when an input changed" clang_tidy_cache_tests.sh)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux") # where CI runs them
	gnubase_add_shell_test("CI installs its packages from the next mirror when the first is slow" ci_apt_install_tests.sh)
	gnubase_add_shell_test("the translation tool sorts a language and prints what it lacks" translations_tests.sh)
	gnubase_add_shell_test("clang-tidy shards check every file of GNUbase's own once" clang_tidy_shard_tests.sh)
endif()
gnubase_add_shell_test("the plugin hosts' IPC budget report marks and warns of measurements over the budget" ipc_budget_tests.sh)
gnubase_add_shell_test("the keyword guard blocks private keywords in commits and pull requests" keyword_guard_tests.sh)
gnubase_add_shell_test("a failed CI run on main is reported in an issue" report_ci_failure_tests.sh)
gnubase_add_shell_test("the review agent skips pushes that only merge the base branch cleanly" review_skip_tests.sh)
gnubase_add_shell_test("the license header check lists files without the SPDX header" spdx_check_tests.sh)
gnubase_add_shell_test("tidy-changed.sh checks the changed lines and compiles the changed files" tidy_changed_tests.sh)

# Benchmarks print measurements for design notes; they are not part of the test run.
option(GNUBASE_BENCHMARKS "Build the benchmarks in tests/bench" OFF)
if(GNUBASE_BENCHMARKS)
	add_subdirectory(bench)
endif()
