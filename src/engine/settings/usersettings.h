// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/settings/store.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace gnubase::engine
{
	class CommandContext;
	class Engine;
}

namespace gnubase::engine::settings
{
	// The user's settings for GNUbase as a whole, in settings.json in the settings folder. Each one is read where its
	// feature lives; the preferences dialog (#162, docs/features/preferences.md) shows those that are preferences.
	inline constexpr Key<double> g_uiScale{"ui.scale"};
	inline constexpr Key<std::string> g_uiTheme{"ui.theme"};
	inline constexpr Key<std::string> g_audioAutoMonitoring{"audio.autoMonitoring"};
	inline constexpr Key<std::string> g_audioBackend{"audio.backend"};
	inline constexpr Key<std::string> g_audioDevice{"audio.device"};
	inline constexpr Key<std::string> g_audioEqTransition{"audio.eqTransition"};
	inline constexpr Key<std::string> g_audioFallbackDevice{"audio.fallbackDevice"};
	inline constexpr Key<double> g_audioSampleRate{"audio.sampleRate"};
	inline constexpr Key<double> g_audioPreRecordSeconds{"audio.preRecordSeconds"};
	inline constexpr Key<double> g_audioListenDim{"audio.listenDim"};
	inline constexpr Key<double> g_audioListenLevel{"audio.listenLevel"};
	inline constexpr Key<bool> g_audioStopAfterPunchOut{"audio.stopAfterPunchOut"};
	inline constexpr Key<std::string> g_audioBroadcastDescription{"audio.broadcastDescription"};
	inline constexpr Key<std::string> g_audioBroadcastAuthor{"audio.broadcastAuthor"};
	inline constexpr Key<std::string> g_audioBroadcastReference{"audio.broadcastReference"};
	inline constexpr Key<std::string> g_audioWaveOver4GB{"audio.waveOver4GB"};
	inline constexpr Key<bool> g_audioMutePreSends{"audio.mutePreSends"};
	inline constexpr Key<bool> g_audioControlRoomExclusiveMonitorPorts{"audio.controlRoomExclusiveMonitorPorts"};
	inline constexpr Key<bool> g_audioControlRoomPhonesPreview{"audio.controlRoomPhonesPreview"};
	// An editing preference the audio engine reads to build the playlists (makePlaylist).
	inline constexpr Key<bool> g_editingTreatMutedAudioLikeDeleted{"editing.treatMutedAudioLikeDeleted"};
	inline constexpr Key<std::string> g_editingOnProcessingSharedClips{"editing.onProcessingSharedClips"};
	inline constexpr Key<Json> g_editingOfflineProcessingFavorites{"editing.offlineProcessingFavorites"};
	inline constexpr Key<bool> g_editingAutomationFollowsEvents{"editing.automationFollowsEvents"};
	inline constexpr Key<std::string> g_editingAutomationWriteMode{"editing.automationWriteMode"};
	inline constexpr Key<int64_t> g_editingMaxUndoSteps{"editing.maxUndoSteps"};
	inline constexpr Key<bool> g_linkEnabled{"link.enabled"};
	inline constexpr Key<bool> g_linkStartStopSync{"link.startStopSync"};
	inline constexpr Key<std::string> g_headTrackingDevice{"headTracking.device"};
	inline constexpr Key<int64_t> g_headTrackingPort{"headTracking.port"};
	// The Ambisonics decoder's binaural decoding (#190, reference manual pp. 860-861): Standard uses the built-in
	// head-related transfer functions, File the measurements of the SOFA file that hrtf.file names.
	inline constexpr Key<std::string> g_hrtfMode{"hrtf.mode"};
	inline constexpr Key<std::string> g_hrtfFile{"hrtf.file"};
	inline constexpr Key<bool> g_meterHoldOnStop{"meter.holdOnStop"};
	inline constexpr Key<bool> g_meterMeasureLoudness{"meter.measureLoudness"};
	inline constexpr Key<std::string> g_meterPosition{"meter.position"};
	inline constexpr Key<bool> g_meterResetOnStart{"meter.resetOnStart"};
	inline constexpr Key<bool> g_meterRmsAes17{"meter.rmsAes17"};
	inline constexpr Key<int64_t> g_meterRmsResolution{"meter.rmsResolution"};
	inline constexpr Key<int64_t> g_audioBlockSize{"audio.blockSize"};
	inline constexpr Key<std::string> g_audioPrefetch{"audio.prefetch"};
	inline constexpr Key<bool> g_audioConstrainLatency{"audio.constrainLatency"};
	inline constexpr Key<double> g_audioConstrainLatencyThreshold{"audio.constrainLatencyThreshold"};
	inline constexpr Key<bool> g_midiChaseNotes{"midi.chaseNotes"};
	inline constexpr Key<bool> g_midiChaseControllers{"midi.chaseControllers"};
	inline constexpr Key<bool> g_midiChasePrograms{"midi.chasePrograms"};
	inline constexpr Key<bool> g_midiChasePitchBend{"midi.chasePitchBend"};
	inline constexpr Key<bool> g_midiChaseBeyondParts{"midi.chaseBeyondParts"};
	inline constexpr Key<bool> g_midiLatencyCompensationDefault{"midi.latencyCompensationDefault"};
	inline constexpr Key<bool> g_midiNeverResetChasedControllers{"midi.neverResetChasedControllers"};
	inline constexpr Key<std::string> g_midiNewControllerEvents{"midi.newControllerEvents"};
	inline constexpr Key<double> g_midiRecordCatchRange{"midi.recordCatchRange"};
	inline constexpr Key<bool> g_midiRecordEnableThru{"midi.recordEnableThru"};
	inline constexpr Key<bool> g_transportReturnToStart{"transport.returnToStart"};

	inline constexpr Key<bool> g_transportVideoFollowsEditing{"transport.videoFollowsEditing"};
	inline constexpr Key<bool> g_midiResetOnStop{"midi.resetOnStop"};
	inline constexpr Key<bool> g_midiSnapPartsToBars{"midi.snapPartsToBars"};
	inline constexpr Key<int64_t> g_midiRetrospectiveEvents{"midi.retrospectiveEvents"};

	// settings.json: every user setting, its version and the migrations from its older versions. A new setting
	// only needs a definition; renaming one or changing what its values mean raises the version and adds a
	// migration, and tests/data/settings gets a file of the new version.
	const Format& userFormat();

	// A setting that maps keys to objects, such as audio.portSettings, with the entry for key changed: members of
	// changes that equal their defaults are removed, the others set, and an entry left empty is removed, so the file
	// keeps only what the user changed.
	Json changeEntry(Json map, const std::string& key, const Json& changes, const Json& defaults);

	// settings.get, settings.set, settings.reset and settings.list for the store, which only the command thread uses.
	// changed runs after settings.set or settings.reset changed values and emitted settings.changed, with the command
	// and the keys of the settings that changed, so it can emit the events that follow from them.
	using Changed = std::function<void(CommandContext& context, const std::vector<std::string>& keys)>;
	void registerCommands(Engine& engine, Store& store, Changed changed);
}
