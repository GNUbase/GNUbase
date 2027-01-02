// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/tracklist.h"
#include "ui/stringtable.h"

#include "ui/canvas.h"
#include "ui/cursors.h"
#include "ui/localization.h"
#include "ui/markers.h"
#include "ui/midipatches.h"
#include "ui/mixer.h"
#include "ui/tempotrack.h"
#include "ui/timeformat.h"
#include "ui/trackmeters.h"
#include "ui/trackpicture.h"
#include "ui/widgets.h"
#include "ui/widgetutils.h"

#include "platform/log.h"
#include "platform/text.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlInput.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/Property.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iterator>
#include <optional>
#include <sstream>
#include <string_view>
#include <tuple>
#include <utility>

namespace gnubase::ui
{
	namespace
	{
		using engine::Json;

		constexpr double g_edge = 4.0;          // dp above a row's lower edge that size its track
		constexpr double g_dragThreshold = 4.0; // dp a press moves before it drags
		constexpr double g_toggleSize = 16.0;   // dp of Show/Hide Automation, in a row's lower left corner
		constexpr double g_toggleGap = 2.0;     // dp at least between it and the row's top and lower edges (#1773)

		constexpr std::array<Rml::EventId, 5> g_rootEvents = {Rml::EventId::Mousedown, Rml::EventId::Dblclick,
			Rml::EventId::Click, Rml::EventId::Mousescroll, Rml::EventId::Change};
		constexpr std::array<Rml::EventId, 2> g_documentEvents = {Rml::EventId::Mousemove, Rml::EventId::Mouseup};

		// The render settings dialog's selects and track.renderInPlace's options they set.
		constexpr std::array<std::pair<const char*, const char*>, 5> g_renderSelects = {
			{{"render-mode", "mode"}, {"render-processing", "processing"}, {"render-format", "sampleFormat"},
				{"render-source", "sourceTracks"}, {"render-source-events", "sourceEvents"}}};

		// What the render settings dialog listens to besides its closing: File Path's button, and the options that
		// limit others.
		constexpr std::array<Rml::EventId, 2> g_renderDialogEvents = {Rml::EventId::Click, Rml::EventId::Change};

		// The render settings dialog's options that depend on others (reference manual pp. 280, 1473, 1476): nothing
		// mixes down while Processing is Dry, and a tail in bars and beats is at most 16 bars, track.renderInPlace's
		// limit, one in seconds at most 60.
		void limitRenderOptions(Rml::Element& dialog)
		{
			if (const auto* processing =
					dynamic_cast<Rml::ElementFormControlSelect*>(dialog.GetElementById("render-processing")))
				if (Rml::Element* mixdown = dialog.GetElementById("render-mixdown"))
				{
					if (processing->GetValue() == "dry")
						mixdown->SetAttribute("disabled", "");
					else
						mixdown->RemoveAttribute("disabled");
				}
			if (const auto* mode =
					dynamic_cast<Rml::ElementFormControlSelect*>(dialog.GetElementById("render-tail-mode")))
				if (Rml::Element* tail = dialog.GetElementById("render-tail"))
				{
					const double limit = mode->GetValue() == "bars" ? 16.0 : 60.0;
					tail->SetAttribute("max", limit);
					if (tail->GetAttribute<double>("value", 0.0) > limit)
						tail->SetAttribute("value", limit);
				}
		}

		// track.renderInPlace's parameters for what Render renders (target) with options (render.options): a
		// selection leaves its tracks as they are, only its events and parts can be muted, and only several tracks
		// that don't render dry mix down, into one event (reference manual pp. 1473, 1476).
		Json renderParameters(Json target, const Json& options)
		{
			target.update(options);
			if (target.value("mixdown", false) &&
				(target.at("tracks").size() < 2 || target.value("processing", std::string()) == "dry"))
				target.erase("mixdown");
			if (target.value("mixdown", false))
				target.erase("mode");
			if (target.contains("events") || target.contains("start"))
			{
				target.erase("sourceTracks");
				target.erase("hideSourceTracks");
			}
			if (!target.contains("events") && !target.contains("start"))
				target.erase("sourceEvents");
			return target;
		}

		// A parameter's name in the parameter selector: with its instrument's or plugin's name.
		std::string parameterName(const Json& target)
		{
			const std::string group = target.at("group").get<std::string>();
			return (group == "Channel" ? "" : group + ": ") + target.at("name").get<std::string>();
		}

		Rml::Property dp(double value)
		{
			return {static_cast<float>(value), Rml::Unit::DP};
		}

		// Whether tracks of the type have track pictures (reference manual p. 194): audio, instrument, MIDI, effect
		// and group channel tracks, and folders with a group channel.
		bool hasTrackPicture(const std::string& type, uint64_t channel)
		{
			return type == "audio" || type == "instrument" || type == "midi" || type == "effect" || type == "group" ||
				(type == "folder" && channel != 0);
		}

		// Ruler tracks' controls (reference manual p. 159).
		bool rulerControl(const std::string& control)
		{
			return control == "timeFormat" || control == "timeOffsetOn" || control == "timeOffset" ||
				control == "setTimeOffset";
		}

		// Marker tracks' controls (reference manual pp. 422-423).
		bool markerControl(const std::string& control)
		{
			return control == "addPositionMarker" || control == "addCycleMarker" || control == "activateMarkerTrack" ||
				control == "markerLocate" || control == "markerCycle" || control == "markerZoom";
		}

		bool markerMenu(const std::string& control)
		{
			return control == "markerLocate" || control == "markerCycle" || control == "markerZoom";
		}

		// The name of a marker track's Locate, Cycle or Zoom list.
		std::string markerMenuName(const StringTable& strings, const std::string& control)
		{
			if (control == "markerLocate")
				return strings.text("trackControls.control.markerLocate");
			if (control == "markerCycle")
				return strings.text("trackControls.control.markerCycle");
			return strings.text("trackControls.control.markerZoom");
		}

		// A marker track's Locate list has its markers and Cycle its cycle markers, after the list's name; every
		// marker track's Zoom list has the active marker track's cycle markers (reference manual p. 424).
		widgets::Options markerOptions(
			const StringTable& strings, const ProjectMarkers& markers, uint64_t track, const std::string& control)
		{
			widgets::Options options = {{"", markerMenuName(strings, control)}};
			for (const MarkerItem& marker : markers.of(control == "markerZoom" ? markers.active : track))
				if (marker.cycle || control == "markerLocate")
					options.emplace_back(std::to_string(marker.id),
						(marker.cycle ? "[" + std::to_string(marker.number) + "]" : std::to_string(marker.number)) +
							(marker.name.empty() ? "" : " " + marker.name));
			return options;
		}

		// The transpose track's controls (reference manual p. 165), besides Switch Time Base.
		bool transposeControl(const std::string& control)
		{
			return control == "transposeMute" || control == "keepInOctave" || control == "transposeLock";
		}

		// The chord track's controls (reference manual pp. 165-166), besides Switch Time Base.
		bool chordControl(const std::string& control)
		{
			return control == "chordRecord" || control == "chordMute" || control == "chordAudition" ||
				control == "resolveDisplayConflicts" || control == "showScales";
		}

		// The video track's controls (reference manual p. 166), besides Mute and Switch Time Base: Lock, Show
		// Thumbnails and Show Frame Numbers.
		bool videoControl(const std::string& control)
		{
			return control == "lock" || control == "showThumbnails" || control == "showFrameNumbers";
		}

		// The arranger track's controls (reference manual p. 164), besides Switch Time Base: Select Active Arranger
		// Chain, Current Item, Current Repeat, Activate Arranger Mode and Open Arranger Editor.
		bool arrangerControl(const std::string& control)
		{
			return control == "arrangerChain" || control == "arrangerItem" || control == "arrangerRepeat" ||
				control == "arrangerMode" || control == "arrangerEditor";
		}

		// What Current Item or Current Repeat shows of the arranger state playing (transport.get's arranger): the
		// event's name, and the repeat of the step's repeats, such as 2/4; nothing outside the chain.
		std::string arrangerText(const Json& arranger, const Json& playing, const std::string& control)
		{
			const auto event = playing.value("event", uint64_t{0});
			const auto step = playing.value("step", int64_t{-1});
			if (control == "arrangerItem")
			{
				for (const Json& each : arranger.value("events", Json::array()))
					if (each.at("id") == event)
						return each.at("name").get<std::string>();
				return "";
			}
			for (const Json& chain : arranger.value("chains", Json::array()))
				if (chain.at("id") == arranger.value("chain", Json()) && step >= 0 &&
					static_cast<size_t>(step) < chain.at("steps").size())
					return std::to_string(playing.value("repeat", int64_t{0}) + 1) + "/" +
						std::to_string(chain.at("steps")[static_cast<size_t>(step)].at("repeats").get<int64_t>());
			return "";
		}

		// What chord.setTrack calls a chord track button.
		std::string chordKey(const std::string& control)
		{
			if (control == "chordRecord")
				return "recordEnable";
			return control == "chordMute" ? "mute" : control;
		}

		// What transpose.setTrack calls a transpose track control.
		std::string transposeKey(const std::string& control)
		{
			if (control == "transposeMute")
				return "mute";
			if (control == "transposeLock")
				return "lock";
			return "keepInOctave";
		}

		// The ruler time formats as the track list's drop-down list names them.
		widgets::Options timeFormatOptions(const StringTable& strings)
		{
			return {{"barsBeats", strings.text("timeFormat.barsBeats")},
				{"seconds", strings.text("timeFormat.seconds")}, {"timecode", strings.text("timeFormat.timecode")},
				{"samples", strings.text("timeFormat.samples")}, {"userFrames", strings.text("timeFormat.userFrames")}};
		}

		// A ruler track's time offset in seconds, and a time in seconds in the track's time base.
		double offsetSeconds(const Json& track, const TimeContext& time)
		{
			const auto offset = track.value("timeOffset", int64_t{0});
			return track.at("timeBase") == "linear" ? static_cast<double>(offset) / time.sampleRate
													: time.tempo.toSeconds(offset);
		}

		int64_t inTimeBase(const Json& track, double seconds, const TimeContext& time)
		{
			return track.at("timeBase") == "linear" ? std::llround(seconds * time.sampleRate)
													: time.tempo.toTicks(seconds);
		}

		// Whether tracks of a type have versions (docs/features/track-versions.md).
		bool hasVersions(const std::string& type)
		{
			return type == "audio" || type == "instrument" || type == "midi";
		}

		// A menu's items for a track's versions (reference manual pp. 231-232): the active one checked, each with its
		// name and its ID, which a click activates on the selected tracks.
		std::string versionItems(const Json& track)
		{
			std::string rml;
			for (const Json& version : track.at("versions"))
			{
				const std::string id = std::to_string(version.at("id").get<int>());
				rml += R"(<menuitem class="track-version)";
				rml += version.at("id") == track.at("activeVersion") ? " checked" : "";
				rml += R"(" data-i18n-user="" version=")";
				rml += id;
				rml += R"(">)";
				rml += Rml::StringUtilities::EncodeRml(version.at("name").get<std::string>());
				// The ID after the name, as the inspector's list shows it (reference manual p. 232).
				rml += R"(<span class="track-version-id">)";
				rml += id;
				rml += "</span></menuitem>";
			}
			return rml;
		}

		// The visible tempo limit that a control of the tempo track sets (tempo.setLimits), or null.
		const char* tempoLimit(const std::string& control)
		{
			if (control == "tempoLowerLimit")
				return "lower";
			return control == "tempoUpperLimit" ? "upper" : nullptr;
		}

		// The tempo track's fields, which TrackList::showTempo fills.
		bool tempoField(const std::string& control)
		{
			return control == "currentTempo" || control == "tempoType" || tempoLimit(control) != nullptr;
		}

		// The controls a track type can have.
		bool applies(const std::string& control, const std::string& type, bool hasChannel)
		{
			// Group Editing (reference manual pp. 196, 274), with or without a group channel.
			if (control == "groupEditing")
				return type == "folder";
			if (type == "ruler" || rulerControl(control))
				return type == "ruler" && rulerControl(control);
			if (type == "marker" || markerControl(control))
				return type == "marker" && markerControl(control);
			// The tempo track's controls are Activate Tempo Track, Lock, Current Tempo, Type of New Tempo Points and
			// Visible Tempo Lower and Upper Limit (reference manual pp. 162-163).
			const bool tempoControl = control == "tempoTrack" || control == "tempoLock" || tempoField(control);
			if (type == "tempo" || tempoControl)
				return type == "tempo" && tempoControl;
			if (type == "transpose" || transposeControl(control))
				return type == "transpose" && (transposeControl(control) || control == "timeBase");
			if (type == "chord" || chordControl(control))
				return type == "chord" && (chordControl(control) || control == "timeBase");
			if (type == "arranger" || arrangerControl(control))
				return type == "arranger" && (arrangerControl(control) || control == "timeBase");
			// The signature track's Lock and Signature Track Options (reference manual pp. 163-164).
			const bool signatureControl = control == "signatureLock" || control == "signatureOptions";
			if (type == "signature" || signatureControl)
				return type == "signature" && signatureControl;
			// A video track has no channel (#198): Mute, Switch Time Base, Lock, Show Thumbnails and Show Frame
			// Numbers. Show Thumbnails and Show Frame Numbers are its controls only.
			if (type == "video" || control == "showThumbnails" || control == "showFrameNumbers")
				return type == "video" && (control == "mute" || videoControl(control) || control == "timeBase");
			if (!hasChannel)
			{
				// A folder without a group channel has Mute and Solo of its own (#2726).
				if (control == "mute" || control == "solo")
					return type == "folder";
				return control == "timeBase" && type != "folder" && type != "ruler" && type != "signature";
			}
			// Volume and Pan (reference manual pp. 192-193): the channel's fader and panner, or a MIDI channel's MIDI
			// volume and pan. A VCA channel has a volume only.
			if (control == "volume")
				return true;
			if (control == "pan")
				return type != "vca";
			if (control == "record" || control == "monitor")
				return type == "audio" || type == "instrument" || type == "midi";
			// Channel Configuration (reference manual p. 209): the audio, group and effect channels.
			if (control == "channelConfiguration")
				return type == "audio" || type == "group" || type == "effect";
			// The MIDI channel and Programs, as in the inspector (reference manual pp. 195, 349, 1108); an instrument
			// track's Programs choose its instrument's programs (p. 194).
			if (control == "program")
				return type == "midi" || type == "instrument";
			// Edit Instrument and Instrument (reference manual p. 194).
			if (control == "editInstrument" || control == "instrument")
				return type == "instrument";
			if (control == "midiChannel" || control == "output")
				return type == "midi";
			// Edit In-Place (reference manual pp. 194, 1261).
			if (control == "editInPlace")
				return type == "midi" || type == "instrument";
			// ASIO Latency Compensation (reference manual p. 193): disabled where it does not apply.
			if (control == "latencyCompensation")
				return true;
			// Show Lanes (reference manual p. 226).
			if (control == "showLanes")
				return type == "audio" || type == "instrument" || type == "midi";
			// Switch Time Base (reference manual pp. 179-180, 229) and Lock (pp. 171-180).
			if (control == "timeBase" || control == "lock")
				return type == "audio" || type == "instrument" || type == "midi" || type == "group" || type == "effect";
			return true;
		}

		// The tooltip of a control that isn't one of the simple buttons in buttonRml.
		std::string controlTitle(const StringTable& strings, const std::string& control)
		{
			if (control == "mute")
				return strings.text("trackControls.control.mute");
			if (control == "solo")
				return strings.text("trackControls.control.solo");
			if (control == "record" || control == "chordRecord")
				return strings.text("trackControls.control.record");
			if (control == "monitor")
				return strings.text("trackControls.control.monitor");
			if (control == "read")
				return strings.text("trackControls.control.read");
			if (control == "write")
				return strings.text("trackControls.control.write");
			if (control == "trim")
				return strings.text("trackControls.control.trim");
			if (control == "timeBase")
				return strings.text("trackControls.control.timeBase");
			if (control == "lock")
				return strings.text("trackControls.control.lock");
			if (control == "tempoTrack")
				return strings.text("trackControls.control.tempoTrack");
			if (control == "timeOffsetOn")
				return strings.text("trackControls.control.timeOffsetOn");
			if (control == "transposeMute")
				return strings.text("trackControls.control.transposeMute");
			if (control == "keepInOctave")
				return strings.text("trackControls.control.keepInOctave");
			if (control == "transposeLock")
				return strings.text("trackControls.control.transposeLock");
			if (control == "signatureLock")
				return strings.text("trackControls.control.signatureLock");
			if (control == "tempoLock")
				return strings.text("trackControls.control.tempoLock");
			if (control == "chordMute")
				return strings.text("trackControls.control.chordMute");
			if (control == "resolveDisplayConflicts")
				return strings.text("trackControls.control.resolveDisplayConflicts");
			if (control == "showScales")
				return strings.text("trackControls.control.showScales");
			if (control == "showThumbnails")
				return strings.text("trackControls.control.showThumbnails");
			if (control == "showFrameNumbers")
				return strings.text("trackControls.control.showFrameNumbers");
			if (control == "arrangerMode")
				return strings.text("trackControls.control.arrangerMode");
			if (control == "arrangerEditor")
				return strings.text("trackControls.control.arrangerEditor");
			if (control == "addPositionMarker")
				return strings.text("trackControls.control.addPositionMarker");
			if (control == "addCycleMarker")
				return strings.text("trackControls.control.addCycleMarker");
			if (control == "activateMarkerTrack")
				return strings.text("trackControls.control.activateMarkerTrack");
			if (control == "groupEditing")
				return strings.text("trackControls.control.groupEditing");
			if (control == "channelConfiguration")
				return strings.text("trackControls.control.channelConfiguration");
			if (control == "editInPlace")
				return strings.text("trackControls.control.editInPlace");
			if (control == "latencyCompensation")
				return strings.text("trackControls.control.latencyCompensation");
			if (control == "showLanes")
				return strings.text("trackControls.control.showLanes");
			if (control == "editInstrument")
				return strings.text("trackControls.control.editInstrument");
			throw std::out_of_range("no track control " + control);
		}

		// The letter on a control's button.
		std::string controlShort(const StringTable& strings, const std::string& control)
		{
			if (control == "mute")
				return strings.text("trackControls.muteShort");
			if (control == "solo")
				return strings.text("trackControls.soloShort");
			if (control == "timeBase")
				return strings.text("trackControls.timeBaseShort");
			if (control == "tempoTrack")
				return strings.text("trackControls.tempoTrackShort");
			if (control == "timeOffsetOn")
				return strings.text("trackControls.timeOffsetOnShort");
			if (control == "transposeMute")
				return strings.text("trackControls.transposeMuteShort");
			if (control == "keepInOctave")
				return strings.text("trackControls.keepInOctaveShort");
			if (control == "transposeLock")
				return strings.text("trackControls.transposeLockShort");
			if (control == "signatureLock")
				return strings.text("trackControls.signatureLockShort");
			if (control == "tempoLock")
				return strings.text("trackControls.tempoLockShort");
			if (control == "chordMute")
				return strings.text("trackControls.chordMuteShort");
			if (control == "resolveDisplayConflicts")
				return strings.text("trackControls.resolveDisplayConflictsShort");
			if (control == "showScales")
				return strings.text("trackControls.showScalesShort");
			if (control == "showThumbnails")
				return strings.text("trackControls.showThumbnailsShort");
			if (control == "showFrameNumbers")
				return strings.text("trackControls.showFrameNumbersShort");
			if (control == "arrangerMode")
				return strings.text("trackControls.arrangerModeShort");
			if (control == "arrangerEditor")
				return strings.text("trackControls.arrangerEditorShort");
			if (control == "activateMarkerTrack")
				return strings.text("trackControls.activateMarkerTrackShort");
			if (control == "groupEditing")
				return strings.text("trackControls.groupEditingShort");
			if (control == "latencyCompensation")
				return strings.text("trackControls.latencyCompensationShort");
			throw std::out_of_range("no track control " + control);
		}

		// How a control looks in its button, its field, or the ruler tracks' drop-down list and display.
		std::string buttonRml(const StringTable& strings, const std::string& control)
		{
			const auto encode = [](const std::string& text) { return Rml::StringUtilities::EncodeRml(text); };
			if (control == "currentTempo")
				return R"(<input type="text" class="current-tempo" control="currentTempo" data-i18n-help="help.trackControl.currentTempo" title=")" +
					encode(strings.text("trackControls.control.currentTempo")) + R"("/>)";
			if (control == "tempoLowerLimit")
				return R"(<input type="text" class="current-tempo" control="tempoLowerLimit" data-i18n-help="help.trackControl.tempoLowerLimit" title=")" +
					encode(strings.text("trackControls.control.tempoLowerLimit")) + R"("/>)";
			if (control == "tempoUpperLimit")
				return R"(<input type="text" class="current-tempo" control="tempoUpperLimit" data-i18n-help="help.trackControl.tempoUpperLimit" title=")" +
					encode(strings.text("trackControls.control.tempoUpperLimit")) + R"("/>)";
			if (control == "tempoType")
				return R"(<select class="tempo-type" control="tempoType" data-i18n-help="help.trackControl.tempoType" title=")" +
					encode(strings.text("trackControls.control.tempoType")) + R"("><option value="ramp">)" +
					encode(strings.text("trackControls.tempoRamp")) + R"(</option><option value="step">)" +
					encode(strings.text("trackControls.tempoStep")) + R"(</option><option value="auto">)" +
					encode(strings.text("trackControls.tempoAuto")) + R"(</option></select>)";
			if (control == "timeFormat")
				return R"(<select class="time-format" control="timeFormat" data-i18n-help="help.trackControl.timeFormat" title=")" +
					encode(strings.text("trackControls.control.timeFormat")) + R"("/>)";
			if (control == "chordAudition")
				return R"(<select class="chord-audition" control="chordAudition" data-i18n-help="help.trackControl.chordAudition" title=")" +
					encode(strings.text("trackControls.control.chordAudition")) + R"("/>)";
			if (control == "arrangerChain")
				return R"(<select class="arranger-chain" control="arrangerChain" data-i18n-help="help.trackControl.arrangerChain" title=")" +
					encode(strings.text("trackControls.control.arrangerChain")) + R"("/>)";
			if (control == "arrangerItem")
				return R"(<textdisplay class="display arranger-item" control="arrangerItem" data-i18n-help="help.trackControl.arrangerItem" title=")" +
					encode(strings.text("trackControls.control.arrangerItem")) + R"(" disabled/>)";
			if (control == "arrangerRepeat")
				return R"(<textdisplay class="display arranger-repeat" control="arrangerRepeat" data-i18n-help="help.trackControl.arrangerRepeat" title=")" +
					encode(strings.text("trackControls.control.arrangerRepeat")) + R"(" disabled/>)";
			if (control == "output")
				return R"(<select class="midi-output" control="output" data-i18n-help="help.trackControl.output" title=")" +
					encode(strings.text("trackControls.control.output")) + R"("/>)";
			if (control == "midiChannel")
				return R"(<select class="midi-channel" control="midiChannel" data-i18n-help="help.trackControl.midiChannel" title=")" +
					encode(strings.text("trackControls.control.midiChannel")) + R"("/>)";
			if (control == "program")
				return R"(<select class="program" control="program" data-i18n-help="help.trackControl.program" title=")" +
					encode(strings.text("trackControls.control.program")) + R"("/>)";
			if (control == "instrument")
				return R"(<select class="instrument" control="instrument" data-i18n-help="help.trackControl.instrument" title=")" +
					encode(strings.text("trackControls.control.instrument")) + R"("/>)";
			if (control == "volume")
				return R"(<slider class="volume" control="volume" data-i18n-help="help.trackControl.volume" title=")" +
					encode(strings.text("trackControls.control.volume")) +
					R"(" scale="volume" unit="dB" decimals="1" min="-144" max="6" default="0" step="0.1"/>)";
			if (control == "pan")
				return R"(<slider class="pan" control="pan" data-i18n-help="help.trackControl.pan" title=")" +
					encode(strings.text("trackControls.control.pan")) +
					R"(" unit="pan" min="-1" max="1" default="0" step="0.01"/>)";
			if (control == "timeOffset")
				return R"(<textdisplay class="display time-offset" control="timeOffset" data-i18n-help="help.trackControl.timeOffset" title=")" +
					encode(strings.text("trackControls.control.timeOffset")) + R"("/>)";
			if (control == "setTimeOffset")
				return R"(<button class="set-time-offset" control="setTimeOffset" data-i18n-help="help.trackControl.setTimeOffset" keepselection="" title=")" +
					encode(strings.text("trackControls.control.setTimeOffset")) + R"(">)" +
					encode(strings.text("trackControls.setTimeOffsetShort")) + "</button>";
			if (control == "signatureOptions")
				return R"(<select class="signature-options" control="signatureOptions" data-i18n-help="help.trackControl.signatureOptions" title=")" +
					encode(strings.text("trackControls.control.signatureOptions")) + R"("/>)";
			if (markerMenu(control))
				return R"(<select class="marker-menu" control=")" + control + R"(" title=")" +
					encode(markerMenuName(strings, control)) + R"("/>)";
			struct Look
			{
				const char* content;
				bool letter;
			};
			static const std::map<std::string, Look> looks = {{"mute", {"", true}}, {"solo", {"", true}},
				{"record", {R"(<svg class="icon" src="../icons/track-record-arm.svg"/>)", false}},
				{"monitor", {R"(<svg class="icon" src="../icons/track-monitor.svg"/>)", false}},
				{"read", {R"(<svg class="icon" src="../icons/track-read-automation.svg"/>)", false}},
				{"write", {R"(<svg class="icon" src="../icons/track-write-automation.svg"/>)", false}},
				{"trim", {R"(<svg class="icon" src="../icons/track-trim-automation.svg"/>)", false}},
				{"lock", {R"(<svg class="icon" src="../icons/general-lock.svg"/>)", false}}, {"timeBase", {"", true}},
				{"tempoTrack", {"", true}}, {"timeOffsetOn", {"", true}}, {"transposeMute", {"", true}},
				{"keepInOctave", {"", true}}, {"transposeLock", {"", true}}, {"signatureLock", {"", true}},
				{"tempoLock", {"", true}},
				{"chordRecord", {R"(<svg class="icon" src="../icons/track-record-arm.svg"/>)", false}},
				{"chordMute", {"", true}}, {"resolveDisplayConflicts", {"", true}}, {"showScales", {"", true}},
				{"showThumbnails", {"", true}}, {"showFrameNumbers", {"", true}}, {"arrangerMode", {"", true}},
				{"arrangerEditor", {"", true}}, {"addPositionMarker", {"+", false}}, {"addCycleMarker", {"[+]", false}},
				{"activateMarkerTrack", {"", true}}, {"groupEditing", {"", true}},
				{"channelConfiguration", {"2", false}},
				{"editInPlace", {R"(<svg class="icon" src="../icons/tool-draw.svg"/>)", false}},
				{"editInstrument", {R"(<svg class="icon" src="../icons/track-instrument.svg"/>)", false}},
				{"latencyCompensation", {"", true}},
				{"showLanes", {R"(<svg class="icon" src="../icons/track-lanes.svg"/>)", false}}};
			const Look& look = looks.at(control);
			const std::string title = encode(controlTitle(strings, control));
			const std::string content = look.letter ? encode(controlShort(strings, control)) : look.content;
			// A click on one leaves the track selection as it is (#1852); showState takes keepselection off Solo while
			// ui.selectOnSolo is on (reference manual p. 1600).
			return R"(<button class="toggle )" + control + R"(" control=")" + control +
				R"(" keepselection="" title=")" + title + R"(">)" + content + "</button>";
		}

		bool held(const Rml::Event& event, const char* key)
		{
			return event.GetParameter<int>(key, 0) != 0;
		}

		// Whether the element is a drop-down list or inside one, which keeps Up and Down.
		bool inSelect(const Rml::Element* element)
		{
			for (; element != nullptr; element = element->GetParentNode())
				if (element->GetTagName() == "select")
					return true;
			return false;
		}

		void setClass(Rml::Element& element, const char* name, bool set)
		{
			if (element.IsClassSet(name) != set)
				element.SetClass(name, set);
		}

		// The Solo of a lane's header among a track's switches (PendingClick).
		std::string laneSolo(int lane)
		{
			return "laneSolo" + std::to_string(lane);
		}

		void setDisabled(Rml::Element& element, bool disabled)
		{
			if (disabled == element.HasAttribute("disabled"))
				return;
			if (disabled)
				element.SetAttribute("disabled", "");
			else
				element.RemoveAttribute("disabled");
		}

		void setWidth(Rml::Element* element, double width)
		{
			const Rml::Property value = dp(width);
			if (const Rml::Property* now =
					element == nullptr ? nullptr : element->GetLocalProperty(Rml::PropertyId::Width);
				element != nullptr && (now == nullptr || !(*now == value)))
				element->SetProperty(Rml::PropertyId::Width, value);
		}

		// A width of ui.trackWidths, under key in widths, where it has one.
		std::optional<double> widthOf(const Json& widths, const std::string& key)
		{
			const auto found = widths.find(key);
			return found != widths.end() && found->is_number() ? std::optional<double>(found->get<double>())
															   : std::nullopt;
		}

		// What a track control's gesture changes, as EngineBinding::sendStep names it: the track list's step owner,
		// then e.g. "channel 5 volume".
		std::string stepKey(const std::string& owner, uint64_t channel, const std::string& param)
		{
			return owner + "channel " + std::to_string(channel) + " " + param;
		}
	}

	std::string trackControlRml(const StringTable& strings, const std::string& control)
	{
		return buttonRml(strings, control);
	}

	namespace
	{
		// The index of the group of ui.trackControlGroups that has control, or npos.
		size_t groupOf(const Json& groups, const std::string& control)
		{
			if (groups.is_array())
				for (size_t index = 0; index < groups.size(); ++index)
					if (groups[index].is_array() &&
						std::find(groups[index].begin(), groups[index].end(), control) != groups[index].end())
						return index;
			return std::string::npos;
		}
	}

	TrackList::TrackList(EventDisplay& display, EngineBinding& binding, MeterReader& meters, const StringTable& strings,
		Rml::Element& root)
		: m_display(display), m_binding(binding), m_strings(strings), m_userFrames(binding,
																		  [this](int)
																		  {
																			  if (alive())
																				  showState();
																		  }),
		  m_instruments(binding, [this] { showState(); }), m_stepOwner(binding.stepOwner("track list")),
		  m_outputStep(binding.stepOwner("track list output")), m_root(root.GetObserverPtr()),
		  m_document(root.GetOwnerDocument()), m_meters(std::make_unique<TrackMeters>(meters, binding, root, strings))
	{
		Rml::ElementPtr rows = root.GetOwnerDocument()->CreateElement("div");
		rows->SetClass("track-rows", true);
		m_rows = root.AppendChild(std::move(rows));
		// Shift-click on a selected track deselects it (reference manual p. 219).
		m_rows->SetInnerRML(R"(<listview class="tracks" multiple="" shiftdeselects=""/><div class="drop-line"/>)");
		m_view = m_rows->GetChild(0);
		m_dropLine = m_rows->GetChild(1);
		for (const Rml::EventId id : g_rootEvents)
			root.AddEventListener(id, this);
		root.AddEventListener(Rml::EventId::Blur, this, true);    // blur doesn't bubble
		root.AddEventListener(Rml::EventId::Keydown, this, true); // before the name field takes Escape
		m_view->AddEventListener(g_treeToggleEvent, this);
		for (const Rml::EventId id : g_documentEvents)
			m_document->AddEventListener(id, this);

		const auto selected = [this](const std::function<void(uint64_t)>& each)
		{
			for (const uint64_t track : topSelection())
				each(track);
		};
		m_actions = {
			{"track.selectPrevious", [this] { step(-1); }},
			{"track.selectNext", [this] { step(1); }},
			{"track.rename",
				[this]
				{
					const std::vector<uint64_t> tracks = selectedRows();
					if (!tracks.empty())
						rename(tracks.front());
				}},
			{"track.removeSelected", [this] { removeSelected(); }},
			{"track.muteSelected", [this] { toggleSelected("mute", m_strings.text("undo.muteTracks")); }},
			{"track.soloSelected", [this] { toggleSelected("solo", m_strings.text("undo.soloTracks")); }},
			{"track.recordEnableSelected",
				[this] { toggleSelected("record", m_strings.text("undo.recordEnableTracks")); }},
			{"track.monitorSelected", [this] { toggleSelected("monitor", m_strings.text("undo.monitorTracks")); }},
			{"track.writeSelected",
				[this] { toggleSelected("write", m_strings.text("undo.writeAutomationOfTracks")); }},
			{"track.duplicateSelected",
				[this, selected]
				{
					Json commands = Json::array();
					// The project has one tempo track and one signature track.
					selected(
						[this, &commands](uint64_t track)
						{
							if (const std::string& type = m_tracks[m_index.at(track)].type;
								type != "tempo" && type != "signature")
								commands.push_back(
									{{"command", "track.duplicate"}, {"parameters", {{"track", track}}}});
						});
					transaction(m_strings.text("undo.duplicateTracks"), std::move(commands));
				}},
			{"track.toggleFolding",
				[this, selected]
				{
					// One trackLayout.set for all of them.
					std::set<uint64_t> folders = m_folded;
					selected(
						[this, &folders](uint64_t track)
						{
							if (m_tracks[m_index.at(track)].type != "folder")
								return;
							if (folded(track))
								folders.erase(track);
							else
								folders.insert(track);
						});
					fold(std::move(folders));
				}},
			{"track.foldAll",
				[this]
				{
					std::set<uint64_t> folded;
					for (const Row& row : m_tracks)
						if (row.type == "folder")
							folded.insert(row.id);
					fold(std::move(folded));
				}},
			{"track.unfoldAll", [this] { fold({}); }},
			{"track.showTrackPictures", [this]
				{ m_binding.send("settings.set", {{"key", "ui.showTrackPictures"}, {"value", !m_showPictures}}); }},
			{"track.flipFolding",
				[this]
				{
					std::set<uint64_t> flipped;
					for (const Row& row : m_tracks)
						if (row.type == "folder" && !folded(row.id))
							flipped.insert(row.id);
					fold(std::move(flipped));
				}},
		};
		// Freeze and render in place (docs/features/render-in-place.md): the dialogs' options are the user settings
		// render.freezeTail, render.freezeInserts and render.options, which the commands with current settings use
		// too.
		const auto renderable = [this]
		{
			std::vector<uint64_t> tracks;
			for (const uint64_t track : selection())
				if (const std::string& type = m_tracks[m_index.at(track)].type; type == "audio" || type == "instrument")
					tracks.push_back(track);
			return tracks;
		};
		m_actions["track.freezeSelected"] = [this, renderable] { freezeTracks(renderable(), false); };
		m_actions["track.freezeSelectedSettings"] = [this, renderable] { freezeTracks(renderable(), true); };
		// What Render renders: the selected events and parts, else the selection range, else the selected tracks
		// (reference manual pp. 1474-1477), on audio and instrument tracks; null for nothing.
		const auto renderTarget = [this, renderable]() -> Json
		{
			const auto renders = [this](uint64_t track)
			{
				const auto found = m_index.find(track);
				return found != m_index.end() &&
					(m_tracks[found->second].type == "audio" || m_tracks[found->second].type == "instrument");
			};
			const auto add = [](std::vector<uint64_t>& to, uint64_t id)
			{
				if (std::find(to.begin(), to.end(), id) == to.end())
					to.push_back(id);
			};
			std::vector<uint64_t> tracks;
			const std::vector<uint64_t>& selected = m_display.selection(); // ascending
			if (const Json& project = m_display.project(); project.is_object() && !selected.empty())
			{
				std::vector<uint64_t> events;
				for (const char* kind : {"audioEvents", "audioParts", "midiParts"})
					for (const Json& item : project.at(kind))
						if (const auto id = item.at("id").get<uint64_t>();
							std::binary_search(selected.begin(), selected.end(), id) &&
							renders(item.at("track").get<uint64_t>()))
						{
							events.push_back(id);
							add(tracks, item.at("track").get<uint64_t>());
						}
				return events.empty() ? Json() : Json{{"tracks", tracks}, {"events", events}};
			}
			if (const auto& range = m_display.range(); range && range->end > range->start)
			{
				for (const uint64_t track : range->tracks)
					if (renders(track))
						add(tracks, track);
				return tracks.empty() ? Json() : Json{{"tracks", tracks}, {"start", range->start}, {"end", range->end}};
			}
			tracks = renderable();
			return tracks.empty() ? Json() : Json{{"tracks", tracks}};
		};
		m_actions["track.renderSelected"] = [this, renderTarget]
		{
			if (Json target = renderTarget(); !target.is_null())
				readSetting("render.options", [this, target = std::move(target)](const Json& options)
					{ m_binding.send("track.renderInPlace", renderParameters(target, options)); });
		};
		m_actions["track.renderSettings"] = [this, renderTarget]
		{
			if (Json target = renderTarget(); !target.is_null())
				readSetting("render.options", [this, target = std::move(target)](const Json& options)
					{ openRenderDialog("render-settings.rml", target, options); });
		};
		// The chord track (docs/features/chord-track.md, reference manual pp. 1336, 1341-1344): Chords to MIDI onto the
		// first selected MIDI or instrument track; the other functions take the selected MIDI parts and audio events,
		// else those of the selected tracks, and audio events only outside audio parts (p. 1344). Selected audio parts
		// count as a selection, of nothing: they don't fall back to the tracks' loose audio events.
		const auto noteTracks = [this]
		{
			std::vector<uint64_t> tracks;
			for (const uint64_t track : selection())
				if (const std::string& type = m_tracks[m_index.at(track)].type; type == "midi" || type == "instrument")
					tracks.push_back(track);
			return tracks;
		};
		const auto chordSources = [this](const char* kind)
		{
			std::vector<uint64_t> found;
			const Json& project = m_display.project();
			if (!project.is_object())
				return found;
			const std::vector<uint64_t>& events = m_display.selection(); // ascending
			const auto selected = [&events](const Json& item)
			{ return std::binary_search(events.begin(), events.end(), item.at("id").get<uint64_t>()); };
			bool fromEvents = false;
			for (const char* each : {"midiParts", "audioParts", "audioEvents"})
				for (const Json& item : project.at(each))
					fromEvents = fromEvents || selected(item);
			const std::vector<uint64_t> tracks = selection();
			for (const Json& item : project.at(kind))
				if (item.value("part", uint64_t{0}) == 0 &&
					(fromEvents ? selected(item)
								: std::find(tracks.begin(), tracks.end(), item.at("track").get<uint64_t>()) !=
								tracks.end()))
					found.push_back(item.at("id").get<uint64_t>());
			return found;
		};
		m_actions["track.chordsToMidiSelected"] = [this, noteTracks]
		{
			if (const std::vector<uint64_t> tracks = noteTracks(); !tracks.empty())
				m_binding.send("chord.toMidi", {{"track", tracks.front()}});
		};
		// Create Chord Events: from audio events at once, from MIDI parts with the Create Chord Events dialog's options
		// (pp. 1342-1343); Map to Chord Track with its dialog's mode (p. 1341); Assign Voices to Notes (p. 1342).
		m_actions["track.createChordEventsSelected"] = [this, chordSources]
		{
			if (const std::vector<uint64_t> events = chordSources("audioEvents"); !events.empty())
				m_binding.send("chord.fromAudio", {{"events", events}});
			if (std::vector<uint64_t> parts = chordSources("midiParts"); !parts.empty())
				openChordDialog("create-chord-events.rml", std::move(parts));
		};
		m_actions["track.mapToChordTrackSelected"] = [this, chordSources]
		{
			if (std::vector<uint64_t> parts = chordSources("midiParts"); !parts.empty())
				openChordDialog("map-to-chord-track.rml", std::move(parts));
		};
		m_actions["track.assignVoicesSelected"] = [this, chordSources]
		{
			if (const std::vector<uint64_t> parts = chordSources("midiParts"); !parts.empty())
				m_binding.send("chord.assignVoices", {{"parts", parts}});
		};
		for (const bool enabled : {false, true})
			m_actions[enabled ? "track.enableSelected" : "track.disableSelected"] = [this, enabled]
			{
				Json commands = Json::array();
				for (const uint64_t track : selection())
				{
					const std::string& type = m_tracks[m_index.at(track)].type;
					if (type == "audio" || type == "instrument" || type == "midi")
						commands.push_back(
							{{"command", "track.set"}, {"parameters", {{"track", track}, {"enabled", enabled}}}});
				}
				transaction(m_strings.text(enabled ? "undo.enableTracks" : "undo.disableTracks"), std::move(commands));
			};
		// Set Record Folder (reference manual p. 343): one folder for all selected audio tracks.
		m_actions["track.setRecordFolderSelected"] = [this]
		{
			std::vector<uint64_t> tracks = selection();
			tracks.erase(std::remove_if(tracks.begin(), tracks.end(),
							 [this](uint64_t track) { return m_tracks[m_index.at(track)].type != "audio"; }),
				tracks.end());
			if (tracks.empty() || !m_chooseFolder)
				return;
			m_chooseFolder(m_strings.text("fileDialog.recordFolder"),
				[this, tracks, list = m_root](const std::string& folder)
				{
					if (!list)
						return; // the project window is gone
					Json commands = Json::array();
					for (const uint64_t track : tracks)
						if (m_index.count(track) != 0) // removed while the dialog was open
							commands.push_back({{"command", "track.set"},
								{"parameters", {{"track", track}, {"recordFolder", folder}}}});
					transaction(m_strings.text("undo.setRecordFolder"), std::move(commands));
				});
		};
		// Folder tracks (docs/features/folder-tracks.md, reference manual pp. 222-225).
		for (const bool on : {false, true})
		{
			m_actions[on ? "track.enableSelectedGroupChannels" : "track.disableSelectedGroupChannels"] = [this, on]
			{
				Json commands = Json::array();
				for (const uint64_t track : selection())
					if (m_tracks[m_index.at(track)].type == "folder")
						commands.push_back(
							{{"command", "track.set"}, {"parameters", {{"track", track}, {"groupChannel", on}}}});
				transaction(
					m_strings.text(on ? "undo.enableGroupChannels" : "undo.disableGroupChannels"), std::move(commands));
			};
			m_actions[on ? "track.moveSelectedToNewFolderWithGroupChannel" : "track.moveSelectedToNewFolder"] =
				[this, on]
			{
				// A new folder where the first of them was, with them inside; marker tracks, the tempo track and the
				// signature track stay at the top level.
				Json tracks = Json::array();
				for (const uint64_t track : topSelection())
					if (const std::string& type = m_tracks[m_index.at(track)].type;
						type != "marker" && type != "tempo" && type != "signature")
						tracks.push_back(track);
				if (tracks.empty())
					return;
				const auto first = tracks[0].get<uint64_t>();
				const uint64_t parent = m_tracks[m_index.at(first)].parent;
				int64_t index = 0;
				for (const Row& row : m_tracks)
				{
					if (row.id == first)
						break;
					index += row.parent == parent ? 1 : 0;
				}
				m_binding.send("track.add",
					{{"type", "folder"}, {"parent", parent}, {"index", index}, {"groupChannel", on},
						{"tracks", std::move(tracks)}});
			};
		}

		// Automation tracks (#121, reference manual p. 880).
		m_actions["track.toggleAutomationSelected"] = [this]
		{
			const std::vector<uint64_t> tracks = selectedRows();
			const bool show = std::any_of(
				tracks.begin(), tracks.end(), [this](uint64_t track) { return !m_display.automationShown(track); });
			for (const uint64_t track : tracks)
				if (automatable(m_tracks[m_index.at(track)]))
					m_display.showAutomation(track, show);
		};
		m_actions["track.showUsedAutomation"] = [this] { m_display.showUsedAutomation(); };
		// Lanes (#99, reference manual pp. 226-227): Show Lanes, Clean Up Lanes and Create Tracks from Lanes (#2894).
		const auto withLanes = [this]
		{
			std::vector<uint64_t> tracks;
			for (const uint64_t track : selection())
				if (const std::string& type = m_tracks[m_index.at(track)].type;
					type == "audio" || type == "instrument" || type == "midi")
					tracks.push_back(track);
			return tracks;
		};
		for (const auto& [action, command] : {std::pair{"track.cleanUpLanesSelected", "track.cleanUpLanes"},
				 std::pair{"track.createFromLanesSelected", "track.fromLanes"},
				 std::pair{"trackVersions.toLanes", "trackVersion.toLanes"}})
			m_actions[action] = [this, withLanes, command = std::string(command)]
			{
				if (const std::vector<uint64_t> tracks = withLanes(); !tracks.empty())
					m_binding.send(command, {{"tracks", tracks}}, refusal());
			};
		m_actions["trackVersions.fromLanes"] = [this] { createVersionsFromLanes(); };
		m_actions["track.toggleLanesSelected"] = [this, withLanes]
		{
			const std::vector<uint64_t> tracks = withLanes();
			const bool show = std::any_of(
				tracks.begin(), tracks.end(), [this](uint64_t track) { return !m_display.lanesShown(track); });
			for (const uint64_t track : tracks)
				m_display.showLanes(track, show);
		};
		m_actions["track.hideAllAutomation"] = [this] { m_display.hideAllAutomation(); };
		// The automation panel's Show options (reference manual p. 893), whose Used Only the panel's setting has.
		for (const auto& [name, group] : {std::pair{"Volume", "volume"}, std::pair{"Pan", "pan"}, std::pair{"Eq", "eq"},
				 std::pair{"Dynamics", "dynamics"}, std::pair{"Sends", "sends"}, std::pair{"Inserts", "inserts"}})
			m_actions[std::string("automation.show") + name] = [this, group = std::string(group)]
			{
				m_binding.send("settings.get", {{"key", "ui.automationPanel"}},
					[this, group, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
					{
						if (!alive.expired() && result.ok())
							m_display.showAutomationGroup(group, result.value.at("value").value("usedOnly", false));
					});
			};
		// Copying automation to other tracks (#125, reference manual pp. 878-879), between the locators, which the
		// engine takes.
		for (const char* which : {"copy", "paste"})
		{
			const std::string prefix = std::string("track.") + which;
			m_actions[prefix + "AutomationAll"] = [this, which]
			{ m_binding.send(std::string("automation.") + which, Json::object()); };
			m_actions[prefix + "AutomationSelected"] = [this, which]
			{
				if (const std::vector<uint64_t> tracks = selectedRows(); !tracks.empty())
					m_binding.send(std::string("automation.") + which, {{"tracks", tracks}});
			};
		}
		m_actions["track.copyAutomationSelectedParameters"] = [this]
		{
			if (const std::vector<uint64_t> lanes = selectedLanes(); !lanes.empty())
				m_binding.send("automation.copy", {{"lanes", lanes}});
		};
		m_actions["track.pasteAutomationSelectedParameters"] = [this] { pasteSelectedParameters(); };
		// Deleting automation, the automation panel's Automation Functions menu (reference manual p. 889,
		// docs/features/automation-panel.md): automation.delete takes the range, default the locators.
		m_actions["automation.deleteAll"] = [this] { m_binding.send("automation.delete", Json::object()); };
		m_actions["automation.deleteSelectedTracks"] = [this]
		{
			if (const std::vector<uint64_t> tracks = selectedRows(); !tracks.empty())
				m_binding.send("automation.delete", {{"tracks", tracks}});
		};
		// Fill Gaps on Selected Tracks, and with the controls' current values (p. 889).
		for (const auto& [action, currentValue] :
			{std::pair{"automation.fillGapsSelectedTracks", false}, std::pair{"automation.fillGapsCurrentValue", true}})
			m_actions[action] = [this, currentValue = currentValue]
			{
				if (const std::vector<uint64_t> tracks = selectedRows(); !tracks.empty())
					m_binding.send("automation.fillGaps", {{"tracks", tracks}, {"currentValue", currentValue}});
			};
		// Select All Events (p. 875): every point of the selected automation tracks.
		m_actions["automation.selectAllEvents"] = [this] { m_display.selectAllPoints(selectedLanes()); };
		m_actions["automation.deleteInRange"] = [this]
		{
			m_binding.send("transport.get", Json::object(),
				[this](const engine::Result& transport)
				{
					if (!transport.ok())
						return;
					m_binding.send("automation.delete",
						{{"start", transport.value.at("left")}, {"end", transport.value.at("right")}});
				});
		};
		// Freeze Trim Automation of Selected Tracks (p. 889).
		m_actions["automation.freezeTrimSelectedTracks"] = [this]
		{
			if (const std::vector<uint64_t> tracks = selection(); !tracks.empty())
				m_binding.send("automation.freezeTrim", {{"tracks", tracks}});
		};
		m_parameterMenu = m_document->GetElementById("automation-parameter-menu");
		if (m_parameterMenu != nullptr)
			for (const Rml::EventId id : {Rml::EventId::Click, Rml::EventId::Change})
				m_parameterMenu->AddEventListener(id, this);
		// Track versions (#165, docs/features/track-versions.md) of the selected audio, instrument and MIDI tracks.
		for (const auto& [action, command] : {std::pair{"trackVersions.new", "trackVersion.add"},
				 std::pair{"trackVersions.duplicate", "trackVersion.duplicate"},
				 std::pair{"trackVersions.remove", "trackVersion.remove"},
				 std::pair{"trackVersions.assignCommonId", "trackVersion.assignCommonId"}})
			m_actions[action] = [this, command = std::string(command)]
			{
				if (const std::vector<uint64_t> tracks = versioned(); !tracks.empty())
					m_binding.send(command, {{"tracks", tracks}});
			};
		m_actions["trackVersions.rename"] = [this] { openRenameDialog(); };
		m_actions["trackVersions.selectSameId"] = [this]
		{
			const std::vector<uint64_t> tracks = versioned();
			if (tracks.empty())
				return;
			const Json& all = m_display.project().at("tracks");
			const Json& id = all.at(m_index.at(tracks.front())).at("activeVersion");
			std::vector<uint64_t> same;
			for (const Json& track : all)
				for (const Json& version : track.value("versions", Json::array()))
					if (version.at("id") == id)
						same.push_back(track.at("id").get<uint64_t>());
			select(same);
		};
		m_versionMenu = m_document->GetElementById("track-versions-list");
		if (m_versionMenu != nullptr)
			m_versionMenu->AddEventListener(Rml::EventId::Click, this);
		m_versionsMenu = m_document->GetElementById("track-versions-menu");
		if (m_versionsMenu != nullptr)
			m_versionsMenu->AddEventListener(Rml::EventId::Click, this);
		// Switch Presets and the chosen preset's name in the list's lower corners (reference manual p. 191).
		m_presetsMenu = m_document->GetElementById("track-presets-menu");
		if (m_presetsMenu != nullptr)
			m_presetsMenu->AddEventListener(Rml::EventId::Click, this);
		m_presetName = m_document->GetElementById("track-preset-name");

		const auto renderState = [this](const Json& tracks, bool rendering, uint64_t job)
		{
			if (rendering)
				m_renderJobs[job] = tracks.get<std::set<uint64_t>>();
			else
				m_renderJobs.erase(job);
			m_rendering.clear();
			for (const auto& [id, locked] : m_renderJobs)
				m_rendering.insert(locked.begin(), locked.end());
			showState();
		};
		m_subscriptions.push_back(m_binding.on("track.renderingChanged",
			[renderState](const engine::Event& event)
			{
				renderState(event.data.at("tracks"), event.data.at("rendering").get<bool>(),
					event.data.at("job").get<uint64_t>());
			}));
		m_binding.send("track.renderLocks", Json::object(),
			[renderState, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				for (const auto& lock : result.value.at("locks"))
					renderState(lock.at("tracks"), true, lock.at("job").get<uint64_t>());
			});

		// Colorize Tracks and Folder Tracks (reference manual pp. 1621-1622): whether values changed them.
		const auto colorSettings = [this](const Json& values)
		{
			bool changed = false;
			for (const auto& [key, flag] : {std::pair{"ui.colorizeTracks", &m_colorizeTracks},
					 std::pair{"ui.colorizeFolderTracks", &m_colorizeFolders}})
				if (const auto value = values.find(key); value != values.end() && value->is_boolean())
				{
					*flag = value->get<bool>();
					changed = true;
				}
			if (const auto value = values.find("ui.colorStrength"); value != values.end() && value->is_number_integer())
			{
				m_colorStrength = value->get<int64_t>();
				changed = true;
			}
			return changed;
		};
		for (const char* key : {"ui.colorizeTracks", "ui.colorizeFolderTracks", "ui.colorStrength"})
			m_binding.send("settings.get", {{"key", key}},
				[this, colorSettings, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (!alive.expired() && result.ok() &&
						colorSettings(Json{{result.value.at("key").get<std::string>(), result.value.at("value")}}))
						showState();
				});
		// After the display, which keeps the project that showTempo reads.
		m_subscriptions.push_back(
			m_binding.on("tempo.limitsChanged", [this](const engine::Event& /*event*/) { showTempo(); }));
		m_subscriptions.push_back(m_binding.on("settings.changed",
			[this, colorSettings](const engine::Event& event)
			{
				const Json& values = event.data.at("values");
				if (const auto controls = values.find("ui.trackControls"); controls != values.end())
					loadControls(*controls);
				if (const auto devices = values.find("midi.devices"); devices != values.end())
				{
					m_devices = *devices;
					m_devicesKnown = true;
					showState();
				}
				if (const auto widths = values.find("ui.trackWidths"); widths != values.end())
					loadWidths(*widths);
				if (const auto groups = values.find("ui.trackControlGroups"); groups != values.end())
					loadGroups(*groups);
				if (const auto presets = values.find("ui.trackControlPresets"); presets != values.end())
					loadPresets(*presets);
				if (const auto type = values.find("editing.tempoType"); type != values.end() && type->is_string())
				{
					m_tempoType = type->get<std::string>();
					showTempo();
				}
				if (const auto warn = values.find("ui.removeTracksWarning"); warn != values.end() && warn->is_boolean())
					m_warnBeforeRemoving = warn->get<bool>();
				if (const auto only = values.find("ui.upDownSelectsTracksOnly");
					only != values.end() && only->is_boolean())
					m_upDownTracksOnly = only->get<bool>();
				if (const auto solo = values.find("ui.selectOnSolo"); solo != values.end() && solo->is_boolean())
				{
					m_selectOnSolo = solo->get<bool>();
					showState();
				}
				if (const auto name = values.find("ui.showVersionName"); name != values.end() && name->is_boolean())
				{
					m_showVersionName = name->get<bool>();
					showState();
				}
				if (const auto pictures = values.find("ui.showTrackPictures");
					pictures != values.end() && pictures->is_boolean())
				{
					m_showPictures = pictures->get<bool>();
					showState();
				}
				if (colorSettings(values))
					showState();
			}));
		for (const std::pair<const char*, bool*>& setting : {std::pair{"ui.removeTracksWarning", &m_warnBeforeRemoving},
				 std::pair{"ui.upDownSelectsTracksOnly", &m_upDownTracksOnly},
				 std::pair{"ui.showVersionName", &m_showVersionName}})
			m_binding.send("settings.get", {{"key", setting.first}},
				[value = setting.second, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (!alive.expired() && result.ok() && result.value.at("value").is_boolean())
						*value = result.value.at("value").get<bool>();
				});
		m_binding.send("settings.get", {{"key", "ui.selectOnSolo"}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok() && result.value.at("value").is_boolean())
				{
					m_selectOnSolo = result.value.at("value").get<bool>();
					showState();
				}
			});
		m_binding.send("settings.get", {{"key", "ui.showTrackPictures"}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok() && result.value.at("value").is_boolean())
				{
					m_showPictures = result.value.at("value").get<bool>();
					showState();
				}
			});
		// The arranger track's controls follow arranger.changed: arranger.setMode isn't an undo step, so no project
		// read follows it. Turning arranger mode off or switching to an empty chain announces no transport.changed,
		// so Current Item and Current Repeat read the transport again, as the arranger editor does.
		m_subscriptions.push_back(m_binding.on("arranger.changed",
			[this](const engine::Event& event)
			{
				m_arranger = event.data;
				m_arrangerHanded = m_binding.handed();
				showState();
				m_binding.send("transport.get", Json::object(),
					[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
					{
						if (!alive.expired() && result.ok())
							followTransport(result.value);
					});
			}));
		// Current Tempo follows the project cursor, also while playing (#831), when the cursor moves without events.
		m_subscriptions.push_back(
			m_binding.on("transport.changed", [this](const engine::Event& event) { followTransport(event.data); }));
		m_binding.send("transport.get", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					followTransport(result.value);
			});
		m_binding.send("settings.get", {{"key", "editing.tempoType"}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok() || !result.value.at("value").is_string())
					return;
				m_tempoType = result.value.at("value").get<std::string>();
				showTempo();
			});
		// The MIDI devices for Programs (reference manual p. 1113).
		m_binding.send("settings.get", {{"key", "midi.devices"}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok() || m_devicesKnown) // gone, or newer changes win
					return;
				m_devices = result.value.at("value");
				showState();
			});
		m_subscriptions.push_back(m_binding.on("midi.changed",
			[this](const engine::Event& event)
			{
				m_portsKnown = true;
				readOutputPorts(event.data);
			}));
		m_binding.send("midi.ports", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok() && !m_portsKnown)
					readOutputPorts(result.value);
			});
		m_binding.send("settings.get", {{"key", "ui.trackControls"}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					loadControls(result.value.at("value"));
			});
		m_binding.send("settings.get", {{"key", "ui.trackControlGroups"}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					loadGroups(result.value.at("value"));
			});
		m_binding.send("settings.get", {{"key", "ui.trackControlPresets"}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					loadPresets(result.value.at("value"));
			});
		m_binding.send("settings.list", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				for (const Json& setting : result.value.at("settings"))
					if (setting.at("key") == "ui.trackWidths")
					{
						m_defaultWidths = setting.at("default");
						loadWidths(setting.at("value"));
						break;
					}
			});
		// Track visibility (#166, docs/features/track-visibility.md): the tracks the Visibility tab hides.
		const auto filter = [this](const Json& visibility)
		{
			m_filtered = visibility.at("hidden").get<std::set<uint64_t>>();
			// The track type filter (reference manual p. 68): the tracks of the types it hides leave the list too.
			m_filteredTypes = visibility.at("hiddenTypes").get<std::set<std::string>>();
			hide();
		};
		const auto readVisibility = [this, filter]
		{
			m_binding.send("trackVisibility.get", Json::object(),
				[filter, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (!alive.expired() && result.ok())
						filter(result.value);
				});
		};
		m_subscriptions.push_back(
			m_binding.on("trackVisibility.changed", [filter](const engine::Event& event) { filter(event.data); }));
		// Track heights and folded folders (#491): the project's, saved with it. Another project starts with its own
		// and without a selection.
		m_subscriptions.push_back(
			m_binding.on("trackLayout.changed", [this](const engine::Event& event) { loadLayout(event.data, false); }));
		// The lanes write passes run on: a W button shows writing while one of its lanes does (reference manual p.
		// 871).
		m_subscriptions.push_back(m_binding.on("automation.writing",
			[this](const engine::Event& event)
			{
				m_writing.clear();
				for (const Json& lane : event.data.at("writingLanes"))
					m_writing.insert(lane.get<uint64_t>());
				m_writingDeltas.clear();
				for (const Json& each : event.data.at("writingDeltas"))
					m_writingDeltas[each.at("lane").get<uint64_t>()] = each.at("delta").get<double>();
				showState();
				place();
			}));
		m_subscriptions.push_back(m_binding.on("automation.copied",
			[this](const engine::Event& event) { m_automationCopied = event.data.value("lanes", 0) > 0; }));
		// Volume and Pan follow channel.changed directly: a step that changes only levels needs no project read
		// (#1881).
		m_subscriptions.push_back(m_binding.on("channel.changed",
			[this](const engine::Event& event)
			{
				if (!alive())
					return;
				const auto channel = event.data.find("channel");
				if (channel == event.data.end() || !channel->is_object())
					return;
				const uint64_t id = channel->value("id", uint64_t{0});
				const Json& state = m_display.project();
				const Json empty = Json::object();
				const Json& project = state.is_object() ? state : empty;
				for (int i = 0; i < m_view->GetNumChildren() && static_cast<size_t>(i) < m_tracks.size(); ++i)
				{
					const Row& row = m_tracks[static_cast<size_t>(i)];
					if (row.channel != id)
						continue;
					Rml::Element* element = m_view->GetChild(i);
					for (const char* control : {"volume", "pan"})
						if (Rml::Element* slider =
								element->QuerySelector(std::string("slider[control=") + control + "]"))
							showLevel(*slider, row, &*channel, project);
				}
			}));
		// The automation moves Volume, Pan and Mute (reference manual p. 873, #2874).
		m_subscriptions.push_back(m_binding.on("automation.values",
			[this](const engine::Event&)
			{
				if (!alive())
					return;
				for (int i = 0; i < m_view->GetNumChildren() && static_cast<size_t>(i) < m_tracks.size(); ++i)
				{
					const Row& row = m_tracks[static_cast<size_t>(i)];
					if (m_binding.moved(row.channel).empty())
						continue;
					const Json* channel = channelOf(row);
					if (channel == nullptr)
						continue;
					Rml::Element* element = m_view->GetChild(i);
					for (const char* control : {"volume", "pan"})
						if (Rml::Element* slider =
								element->QuerySelector(std::string("slider[control=") + control + "]"))
							showLevel(*slider, row, channel, m_display.project());
					if (Rml::Element* mute = element->QuerySelector("[control=mute]");
						mute != nullptr && pendingClick(row.id, "mute") == nullptr)
						setClass(*mute, "checked", m_binding.playing(*channel, "mute").value("mute", false));
					if (Rml::Context* context = m_view->GetContext())
						context->RequestNextUpdate(0);
				}
			}));
		m_subscriptions.push_back(m_binding.on("project.reset",
			[this, readVisibility](const engine::Event&)
			{
				select({});
				m_selectedLanes.clear();
				m_selectedHeaders.clear();
				m_automationCopied = false; // the engine's automation clipboard is empty again
				m_pendingClicks.clear(); // the old project's tracks' clicks, whose ids the new one's may have (#1852)
				m_writing.clear();       // and the lanes its write passes ran on
				m_writingDeltas.clear();
				// A height drag under way was the old project's: its release sends nothing to the new one.
				if (m_drag == Drag::Height || m_drag == Drag::LanePressed || m_drag == Drag::LaneMove ||
					m_drag == Drag::LaneHeight)
					m_drag = Drag::None;
				m_dragTracks.clear();
				m_sizedLanes.clear();
				// Remove Tracks' question, the chord dialogs and the render and freeze dialogs are for the old
				// project's tracks, events or parts: OK would act on whatever has those ids in the new one (#1586).
				for (const Rml::ObserverPtr<Rml::Element>* open : {&m_removeDialog, &m_chordDialog, &m_renderDialog})
					if (auto* dialog = dynamic_cast<Rml::ElementDocument*>(open->get()))
						closeDialog(*dialog, "cancel");
				readVisibility();
				readLayout(true);
			}));
		readVisibility();
		readLayout(false);
		m_display.onLayout([this] { layout(); });
		m_display.onAddTrack([this] { addTrack(); });
		m_display.useLaneSelection([this] { return selectedLanes(true); },
			[this](uint64_t lane)
			{
				m_selectedLanes.clear();
				if (lane != 0)
					m_selectedLanes.insert(lane);
				showLaneSelection();
			},
			[this](uint64_t lane, uint64_t by) // layout() shows it
			{
				if (m_selectedLanes.erase(lane) != 0)
					m_selectedLanes.insert(by);
			});
		m_display.onTracksImported([this](const std::vector<uint64_t>& tracks) { selectAdded(tracks); });
		layout();
	}

	TrackList::~TrackList()
	{
		m_display.onLayout({});
		m_display.onAddTrack({});
		m_display.useLaneSelection({}, {}, {});
		m_display.onTracksImported({});
		if (auto* dialog = dynamic_cast<Rml::ElementDocument*>(m_removeDialog.get()))
		{
			// Nothing removes the tracks any more: the dialog goes too.
			dialog->RemoveEventListener(g_dialogCloseEvent, this);
			closeDialog(*dialog, "cancel");
		}
		if (auto* dialog = dynamic_cast<Rml::ElementDocument*>(m_chordDialog.get()))
		{
			dialog->RemoveEventListener(g_dialogCloseEvent, this);
			closeDialog(*dialog, "cancel");
		}
		if (auto* dialog = dynamic_cast<Rml::ElementDocument*>(m_renderDialog.get()))
		{
			for (const Rml::EventId id : g_renderDialogEvents)
				dialog->RemoveEventListener(id, this);
			dialog->RemoveEventListener(g_dialogCloseEvent, this);
			closeDialog(*dialog, "cancel");
		}
		if (auto* dialog = dynamic_cast<Rml::ElementDocument*>(m_renameDialog.get()))
		{
			// Nothing is renamed any more: the dialog goes too.
			dialog->RemoveEventListener(g_dialogCloseEvent, this);
			closeDialog(*dialog, "cancel");
		}
		if (!alive())
			return;
		if (m_parameterMenu != nullptr)
			for (const Rml::EventId id : {Rml::EventId::Click, Rml::EventId::Change})
				m_parameterMenu->RemoveEventListener(id, this);
		if (m_versionMenu != nullptr)
			m_versionMenu->RemoveEventListener(Rml::EventId::Click, this);
		if (m_versionsMenu != nullptr)
			m_versionsMenu->RemoveEventListener(Rml::EventId::Click, this);
		if (m_presetsMenu != nullptr)
			m_presetsMenu->RemoveEventListener(Rml::EventId::Click, this);
		for (const Rml::EventId id : g_rootEvents)
			m_root->RemoveEventListener(id, this);
		m_root->RemoveEventListener(Rml::EventId::Blur, this, true);
		m_root->RemoveEventListener(Rml::EventId::Keydown, this, true);
		m_view->RemoveEventListener(g_treeToggleEvent, this);
		for (const Rml::EventId id : g_documentEvents)
			m_document->RemoveEventListener(id, this);
	}

	float TrackList::dpRatio() const
	{
		const Rml::Context* context = alive() ? m_root->GetContext() : nullptr;
		return context == nullptr ? 1.0F : context->GetDensityIndependentPixelRatio();
	}

	std::vector<uint64_t> TrackList::selection() const
	{
		std::vector<uint64_t> tracks = selectedRows();
		tracks.erase(std::remove_if(tracks.begin(), tracks.end(),
						 [this](uint64_t track) { return m_tracks[m_index.at(track)].type == "bus"; }),
			tracks.end());
		return tracks;
	}

	std::vector<uint64_t> TrackList::selectedRows() const
	{
		std::vector<uint64_t> tracks;
		if (!alive())
			return tracks;
		std::istringstream split(m_view->GetAttribute<Rml::String>("value", ""));
		for (std::string one; std::getline(split, one, ',');)
			if (const uint64_t id = std::strtoull(one.c_str(), nullptr, 10); m_index.count(id) != 0)
				tracks.push_back(id);
		std::sort(
			tracks.begin(), tracks.end(), [this](uint64_t a, uint64_t b) { return m_index.at(a) < m_index.at(b); });
		return tracks;
	}

	bool TrackList::selectsFolder(bool withGroupChannel) const
	{
		const std::vector<uint64_t> tracks = selection();
		return std::any_of(tracks.begin(), tracks.end(),
			[this, withGroupChannel](uint64_t track)
			{
				const Row& row = m_tracks[m_index.at(track)];
				return row.type == "folder" && (row.channel != 0) == withGroupChannel;
			});
	}

	bool TrackList::selectsType(const std::string& type) const
	{
		const std::vector<uint64_t> tracks = selection();
		return std::any_of(tracks.begin(), tracks.end(),
			[this, &type](uint64_t track) { return m_tracks[m_index.at(track)].type == type; });
	}

	void TrackList::select(const std::vector<uint64_t>& tracks)
	{
		m_added.clear();
		if (!alive())
			return;
		std::string value;
		for (const uint64_t track : tracks)
			value += (value.empty() ? "" : ",") + std::to_string(track);
		m_view->SetAttribute("value", value);
		if (Rml::Context* context = m_view->GetContext())
			context->RequestNextUpdate(0);
		showVersions();
		if (m_onSelected)
			m_onSelected();
	}

	void TrackList::selectAdded(const std::vector<uint64_t>& tracks)
	{
		m_added = tracks;
		showAdded();
	}

	void TrackList::showAdded()
	{
		if (m_added.empty() ||
			!std::all_of(m_added.begin(), m_added.end(), [this](uint64_t track) { return m_index.count(track) != 0; }))
			return;
		const std::vector<uint64_t> tracks = std::exchange(m_added, {});
		std::set<uint64_t> folders = m_folded;
		for (const uint64_t track : tracks)
			for (uint64_t parent = m_tracks[m_index.at(track)].parent; parent != 0;
				parent = m_tracks[m_index.at(parent)].parent)
				folders.erase(parent);
		if (folders != m_folded)
			fold(std::move(folders));
		deselectLanes();
		select(tracks);
		reveal(tracks.back());
		reveal(tracks.front()); // the first one shows also when they don't all fit
	}

	bool TrackList::shows(uint64_t track) const
	{
		const Rml::Element* row = rowElement(track);
		return row != nullptr && !row->IsClassSet("filtered");
	}

	void TrackList::setFolded(uint64_t folder, bool folded)
	{
		std::set<uint64_t> folders = m_folded;
		if (folded)
			folders.insert(folder);
		else
			folders.erase(folder);
		fold(std::move(folders));
	}

	void TrackList::fold(std::set<uint64_t> folders)
	{
		// The engine keeps them with the project (trackLayout.set): the folders that are still there. Only a change
		// goes there, as a set advances the project's revision, which makes it count as modified.
		const auto existing = [this](const std::set<uint64_t>& from)
		{
			Json folded = Json::array();
			for (const uint64_t folder : from)
				if (const auto row = m_index.find(folder);
					row != m_index.end() && m_tracks[row->second].type == "folder")
				{
					folded.push_back(folder);
				}
			return folded;
		};
		const Json before = existing(m_folded);
		m_folded = std::move(folders);
		hide();
		Json folded = existing(m_folded);
		if (folded != before)
			setLayout({{"folded", std::move(folded)}});
	}

	void TrackList::readLayout(bool replace)
	{
		m_binding.send("trackLayout.get", Json::object(),
			[this, replace, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					loadLayout(result.value, replace);
			});
	}

	void TrackList::setLayout(Json parameters)
	{
		const bool folds = parameters.contains("folded");
		if (folds)
			++m_foldsSent;
		m_binding.send("trackLayout.set", std::move(parameters),
			[this, folds, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && folds)
					--m_foldsSent;
				// A set fails as a whole, e.g. for a track that another client removed before the list heard of it. The
				// project keeps what it had, so the list shows that again (#1131).
				if (!alive.expired() && !result.ok())
					readLayout(true);
			});
	}

	void TrackList::loadLayout(const Json& layout, bool replace)
	{
		const std::map<uint64_t, double>& own = m_display.ownTrackHeights();
		// A height drag under way keeps the heights it gave its tracks, which it sends when it ends, comparing them
		// with the heights the engine has: those that came during the drag, too (#1131). Only while it is under way.
		const bool dragging = m_drag == Drag::Height;
		std::map<uint64_t, double> heights;
		if (!replace)
			heights = own;
		if (dragging)
		{
			if (replace)
				m_dragHeights.clear();
			for (const uint64_t track : m_dragTracks)
				if (const auto found = own.find(track); found != own.end())
					heights[track] = found->second;
		}
		for (const Json& item : layout.at("heights"))
		{
			const auto track = item.at("track").get<uint64_t>();
			const auto height = item.at("height").get<double>();
			if (dragging)
				m_dragHeights[track] = height;
			if (!dragging || m_dragTracks.count(track) == 0)
				heights[track] = height;
		}
		m_display.setOwnTrackHeights(std::move(heights));
		// The lanes' as the engine has them, but for those that a drag under way sizes.
		EventDisplay::LaneHeights laneHeights;
		for (const Json& item : layout.value("laneHeights", Json::array()))
			laneHeights[{item.at("track").get<uint64_t>(), item.at("lane").get<int>()}] =
				item.at("height").get<double>();
		m_laneHeights = laneHeights;
		for (const Lane& lane : m_sizedLanes)
			laneHeights[lane] = m_display.laneHeight(lane.first, lane.second);
		m_display.setOwnLaneHeights(std::move(laneHeights));
		// While changes of the list's own are on their way, this is from before the last of them, which replaces it in
		// the engine too (#3191), or is that change itself.
		const auto folded = layout.at("folded").get<std::set<uint64_t>>();
		if (m_foldsSent == 0 && folded != m_folded)
		{
			m_folded = folded;
			hide();
		}
	}

	void TrackList::loadControls(const Json& value)
	{
		m_controls = value.is_object() ? value : Json::object();
		if (alive())
		{
			showState();
			showPresets();
		}
	}

	void TrackList::loadWidths(const Json& value)
	{
		m_widths = value.is_object() ? value : Json::object();
		if (alive())
		{
			showState();
			showPresets();
		}
	}

	void TrackList::loadGroups(const Json& value)
	{
		m_groups = value.is_object() ? value : Json::object();
		if (alive())
		{
			showState();
			showPresets();
		}
	}

	void TrackList::loadPresets(const Json& value)
	{
		m_presets = value.is_object() ? value : Json::object();
		if (alive())
			showPresets();
	}

	// What a track controls preset sets: the three settings with the preset's values for the types it has (reference
	// manual p. 191), a width it doesn't have at the default.
	std::map<std::string, Json> TrackList::presetSettings(const Json& preset) const
	{
		Json controls = m_controls;
		Json groups = m_groups;
		Json widths = m_widths;
		if (!widths.contains("controls") || !widths.at("controls").is_object())
			widths["controls"] = Json::object();
		const Json& presetControls = preset.value("controls", Json::object());
		const Json& presetGroups = preset.value("groups", Json::object());
		const Json presetWidths = preset.value("widths", Json::object());
		const Json defaultAreas = m_defaultWidths.value("controls", Json::object());
		for (auto type = presetControls.begin(); type != presetControls.end(); ++type)
		{
			controls[type.key()] = type.value();
			if (const auto group = presetGroups.find(type.key()); group != presetGroups.end() && !group->empty())
				groups[type.key()] = *group;
			else
				groups.erase(type.key());
			const Json areas = presetWidths.value("controls", Json::object());
			if (const auto width = areas.find(type.key()); width != areas.end())
				widths["controls"][type.key()] = *width;
			else if (const auto fallback = defaultAreas.find(type.key()); fallback != defaultAreas.end())
				widths["controls"][type.key()] = *fallback;
		}
		for (const char* key : {"name", "output"})
			if (const auto width = presetWidths.find(key); width != presetWidths.end())
				widths[key] = *width;
			else if (m_defaultWidths.contains(key))
				widths[key] = m_defaultWidths.at(key);
		return {{"ui.trackControls", controls}, {"ui.trackControlGroups", groups}, {"ui.trackWidths", widths}};
	}

	// The presets in the Switch Presets menu, and the name of the one the settings are those of in the list's left
	// corner (reference manual p. 191).
	void TrackList::showPresets()
	{
		if (!alive())
			return;
		std::string chosen;
		std::string items;
		for (auto preset = m_presets.begin(); preset != m_presets.end(); ++preset)
		{
			if (!preset.value().is_object())
				continue;
			const std::map<std::string, Json> settings = presetSettings(preset.value());
			const bool current = settings.at("ui.trackControls") == m_controls &&
				settings.at("ui.trackControlGroups") == m_groups && settings.at("ui.trackWidths") == m_widths;
			if (current && chosen.empty())
				chosen = preset.key();
			const std::string name = Rml::StringUtilities::EncodeRml(preset.key());
			items += R"(<menuitem preset=")" + name + R"(")";
			items += current && chosen == preset.key() ? " checked" : "";
			items += R"( data-i18n-user="">)" + name + "</menuitem>";
		}
		if (items.empty())
			items = R"(<menuitem disabled="">)" +
				Rml::StringUtilities::EncodeRml(m_strings.text("trackList.noPresets")) + "</menuitem>";
		if (m_presetsMenu != nullptr && m_presetsMenu->GetInnerRML() != items)
			m_presetsMenu->SetInnerRML(items);
		if (m_presetName != nullptr)
		{
			const std::string text = Rml::StringUtilities::EncodeRml(chosen);
			if (m_presetName->GetInnerRML() != text)
				m_presetName->SetInnerRML(text);
		}
	}

	void TrackList::presetsMenuEvent(Rml::Event& event)
	{
		const Rml::Element* item = event.GetTargetElement();
		while (item != nullptr && item != m_presetsMenu && !item->HasAttribute("preset"))
			item = item->GetParentNode();
		if (item == nullptr || item == m_presetsMenu || item->HasAttribute("disabled"))
			return;
		const auto preset = m_presets.find(item->GetAttribute<Rml::String>("preset", ""));
		if (preset == m_presets.end() || !preset->is_object())
			return;
		for (const auto& [key, value] : presetSettings(*preset))
			m_binding.send("settings.set", {{"key", key}, {"value", value}});
	}

	void TrackList::layout()
	{
		if (!alive() || m_layingOut)
			return;
		m_layingOut = true;
		if (m_display.loads() != m_loads)
		{
			m_loads = m_display.loads();
			build();
			showState();
			hide(); // may load the display's lanes again, which lays them out again
		}
		else if (m_display.inPlaceTracks() != m_inPlaceShown || m_display.inPlaceToolbars() != m_toolbarsShown)
		{
			showInPlace();
		}
		place();
		m_layingOut = false;
		showAdded();
	}

	void TrackList::build()
	{
		const Json& project = m_display.project();
		if (!project.is_object())
			return;
		std::vector<Row> tracks;
		std::map<uint64_t, size_t> index;
		for (const Json& track : project.at("tracks"))
		{
			Row row;
			row.id = track.at("id").get<uint64_t>();
			row.type = track.at("type").get<std::string>();
			row.parent = track.at("parent").get<uint64_t>();
			row.channel = track.at("channel").get<uint64_t>();
			row.holds = track.value("versions", Json::array()).size() > 1; // as track.removeEmpty counts them
			if (const auto parent = index.find(row.parent); parent != index.end())
				row.level = tracks[parent->second].level + 1;
			index[row.id] = tracks.size();
			tracks.push_back(row);
		}
		// What Remove Selected Tracks warns about: the kinds the engine's track.removeEmpty counts as content too
		// (emptyTracks in src/engine/document/projectmodel.cpp); change both together.
		for (const char* kind : {"audioEvents", "audioParts", "midiParts", "markers", "automation"})
			for (const Json& item : project.at(kind))
				if (const auto track = index.find(item.at("track").get<uint64_t>()); track != index.end())
					tracks[track->second].holds = true;
		// Folded folders that went stay folded if they come back, e.g. by undo; that's harmless.
		const bool same = tracks.size() == m_tracks.size() &&
			std::equal(tracks.begin(), tracks.end(), m_tracks.begin(), [](const Row& a, const Row& b)
				{ return a.id == b.id && a.type == b.type && a.level == b.level && a.channel == b.channel; });
		m_tracks = std::move(tracks);
		m_index = std::move(index);
		if (same)
			return;
		std::string rml;
		for (const Row& row : m_tracks)
		{
			const bool versions = hasVersions(row.type);
			rml += R"(<listitem value=")" + std::to_string(row.id) + R"(" level=")" + std::to_string(row.level) +
				R"(" type=")" + row.type + (versions ? R"(" class="versions")" : R"(")") +
				R"(><span class="track-color"/>)" +
				// The track's picture square (reference manual pp. 194-196), while Show Track Pictures shows the
				// pictures.
				(hasTrackPicture(row.type, row.channel)
						? R"(<button class="track-picture icon-only" data-i18n-help="help.trackList.picture")"
						  R"( data-i18n-title="trackList.pictureTip" title="Track Picture"/>)"
						: "") +
				// The mark of a track with an extension (#185, reference manual p. 706), shown while it has one.
				(row.type == "audio" ? R"(<svg class="icon track-extension" src="../icons/part-extension.svg"/>)"
									 : "") +
				R"(<span class="track-name" data-i18n-user=""/><input type="text" class="track-name-field" )"
				R"(data-i18n-help="help.trackList.name"/>)" +
				// The Track Versions pop-up menu's arrow, at the right end of the name of a track with versions
				// (reference manual p. 231). It sits in the name's own right padding, so that the name keeps the width
				// the user chose and the controls area keeps its place.
				(versions ? R"(<button class="track-versions-toggle icon-only" menu="track-versions-menu")"
							R"( data-i18n-help="help.trackVersions" data-i18n-title="menu.project.trackVersions")"
							R"( title="Track Versions">)"
							R"(<svg class="icon" src="../icons/general-arrow-down.svg"/></button>)"
						  : "") +
				R"(<div class="track-controls" data-i18n-help="help.trackList.controls"/>)" +
				(row.channel != 0 ? R"(<div class="track-meter"/>)" : "") +
				// The in-place editor's toolbar triangle in the upper right corner, while its editor is open
				// (reference manual p. 1259, in-place-editor.md).
				(row.type == "midi" || row.type == "instrument"
						? R"(<button class="in-place-toolbar-toggle icon-only" keepselection="" )"
						  R"(data-i18n-help="help.trackList.inPlaceToolbar")"
						  R"( data-i18n-title="trackList.inPlaceToolbar" title="Show/Hide Toolbar">)"
						  R"(<svg class="icon" src="../icons/general-arrow-down.svg"/></button>)"
						: "") +
				// Show/Hide Automation in the lower left corner, and the automation tracks below (#121).
				(automatable(row)
						? R"(<button class="automation-toggle icon-only" )"
						  R"(data-i18n-help="help.trackList.showAutomation")"
						  R"( data-i18n-title="menu.trackList.toggleAutomation" title="Show/Hide Automation">)"
						  R"(<svg class="icon" src="../icons/general-arrow-down.svg"/></button>)"
						  R"(<div class="automation-rows"/>)"
						: "") +
				// The headers of the lanes (reference manual p. 227), which are rows of their own as those are.
				(versions ? R"(<div class="automation-rows lane-rows"/>)" : "") + "</listitem>";
		}
		finishRename(false);
		const auto selected = m_view->GetAttribute<Rml::String>("value", "");
		m_view->SetInnerRML(rml);
		localize(*m_view, m_strings);            // the rows' help texts (#1869)
		m_view->SetAttribute("value", selected); // the list view keeps those that are still there
	}

	const Json* TrackList::channelOf(const Row& row) const
	{
		if (row.channel == 0)
			return nullptr;
		for (const Json& channel : m_display.project().at("channels"))
			if (channel.at("id") == row.channel)
				return &channel;
		return nullptr;
	}

	std::vector<std::string> TrackList::controlsOf(const Row& row) const
	{
		if (row.type == "bus") // R and W, as the mixer has them (#2761)
			return {"read", "write"};
		std::vector<std::string> shown;
		const bool hasChannel = row.channel != 0;
		const Json chosen = m_controls.value(row.type, Json::array());
		// Mute and solo are always there (reference manual p. 191), on folders and video tracks without a channel
		// too (#2726, #198); solo only where it applies.
		if ((hasChannel || row.type == "folder" || row.type == "video") &&
			std::find(chosen.begin(), chosen.end(), "mute") == chosen.end())
			shown.emplace_back("mute");
		if ((hasChannel || row.type == "folder") && std::find(chosen.begin(), chosen.end(), "solo") == chosen.end())
			shown.emplace_back("solo");
		for (const Json& control : chosen)
			if (control.is_string() && applies(control.get<std::string>(), row.type, hasChannel))
				shown.push_back(control.get<std::string>());
		return shown;
	}

	void TrackList::showState()
	{
		const Json& project = m_display.project();
		if (!alive() || !project.is_object())
			return;
		// The clicks this project has caught up with, also those of tracks that went (#1852).
		for (auto click = m_pendingClicks.begin(); click != m_pendingClicks.end();)
			click = pendingClick(click->first.first, click->first.second) == nullptr ? m_pendingClicks.erase(click)
																					 : std::next(click);
		showVersions();
		std::map<uint64_t, std::vector<bool>> reading; // each track's automation lanes, whether they read
		for (const Json& lane : project.at("automation"))
			reading[lane.at("track").get<uint64_t>()].push_back(lane.at("read").get<bool>());
		const Json& tracks = project.at("tracks");
		TimeContext time;
		readTimeContext(project, time);
		time.userFramesPerSecond = m_userFrames.framesPerSecond();
		const ProjectMarkers markers = readMarkers(project, time.userFramesPerSecond);
		const Json& arranger = this->arranger();
		std::optional<double> nameWidth = widthOf(m_widths, "name");
		if (!nameWidth)
			nameWidth = widthOf(m_defaultWidths, "name");
		std::optional<double> outputWidth = widthOf(m_widths, "output");
		if (!outputWidth)
			outputWidth = widthOf(m_defaultWidths, "output");
		const Json controlsWidths = m_widths.value("controls", Json::object());
		const Json defaultControls = m_defaultWidths.value("controls", Json::object());
		m_root->SetClass("pictures-shown", m_showPictures);
		m_tempoFields.clear(); // the rows' fields as they are now, for showTempo's frames (#1406)
		for (int i = 0; i < m_view->GetNumChildren() && static_cast<size_t>(i) < m_tracks.size(); ++i)
		{
			Rml::Element* element = m_view->GetChild(i);
			const Row& row = m_tracks[static_cast<size_t>(i)];
			const Json& track = tracks[static_cast<size_t>(i)];
			setClass(*element, "disabled", !track.at("enabled").get<bool>());
			setClass(*element, "frozen", !track.value("frozen", Json()).is_null());
			setClass(*element, "extended", !track.value("extension", Json()).is_null());
			setClass(*element, "rendering", m_rendering.count(row.id) != 0);
			const bool expanded = !folded(row.id);
			if (expanded != element->HasAttribute("expanded"))
			{
				if (expanded)
					element->SetAttribute("expanded", "");
				else
					element->RemoveAttribute("expanded");
			}
			// The color strip (reference manual p. 113): the track's color, which is user data, or the theme's.
			const Json& trackColor = track.at("color");
			const std::string colorValue = trackColor.is_string() ? trackColor.get<std::string>() : std::string();
			if (Rml::Element* strip = element->QuerySelector(".track-color"); strip != nullptr)
			{
				const std::string& value = colorValue;
				if (strip->GetAttribute<Rml::String>("color", "") != value)
				{
					// Only a strip with a color has the attribute, which the themes select (#1314).
					if (value.empty())
					{
						strip->RemoveAttribute("color");
						strip->RemoveProperty("background-color");
					}
					else
					{
						strip->SetAttribute("color", value);
						strip->SetProperty("background-color", value);
					}
				}
				// Colorize Tracks and Folder Tracks (pp. 1621-1622): the row in the color, the strength as its alpha,
				// marked colorized, which keeps the themes' full-row folder look off it. A color that isn't #rrggbb,
				// which a project file can have, tints nothing.
				const bool colorized =
					spanColor(value) != 0 && (row.type == "folder" ? m_colorizeFolders : m_colorizeTracks);
				setClass(*element, "colorized", colorized);
				if (colorized)
				{
					const auto alpha =
						static_cast<size_t>(std::lround(static_cast<double>(m_colorStrength) * 255.0 / 100.0));
					const std::string_view digits = "0123456789abcdef";
					element->SetProperty("background-color", value + digits.at(alpha / 16) + digits.at(alpha % 16));
				}
				else
				{
					element->RemoveProperty("background-color");
				}
			}
			if (Rml::Element* picture = element->QuerySelector(".track-picture"))
				showTrackPicture(*picture, track.value("picture", std::string()),
					track.value("pictureSettings", Json::object()), colorValue);
			// The name, unless it's being typed.
			Rml::Element* label = element->QuerySelector(".track-name");
			if (label != nullptr && row.id != m_renaming)
			{
				std::string text = Rml::StringUtilities::EncodeRml(track.at("name").get<std::string>());
				// With more than one version, the active one's name (reference manual p. 236), unless Show Version Name
				// in Track List is off.
				for (const Json& version : track.value("versions", Json::array()))
					if (m_showVersionName && track.at("versions").size() > 1 &&
						version.at("id") == track.at("activeVersion"))
						text += R"( <span class="track-version">)" +
							Rml::StringUtilities::EncodeRml(version.at("name").get<std::string>()) + "</span>";
				if (label->GetInnerRML() != text)
					label->SetInnerRML(text);
			}
			// The widths of the name and the controls area (reference manual p. 191), which are user data. The name
			// and controls widths fall back to the engine's defaults; before they arrive neither width is set.
			if (nameWidth)
			{
				setWidth(label, *nameWidth);
				setWidth(element->QuerySelector(".track-name-field"), *nameWidth);
			}
			Rml::Element* controls = element->QuerySelector(".track-controls");
			if (controls == nullptr)
				continue;
			const std::vector<std::string> shown = controlsOf(row);
			if (shown.empty())
			{
				setWidth(controls, 0.0); // an empty controls area takes no room
			}
			else
			{
				std::optional<double> width = widthOf(controlsWidths, row.type);
				if (!width)
					width = widthOf(defaultControls, row.type);
				if (width)
					setWidth(controls, *width);
			}
			// A group's controls (ui.trackControlGroups) go in one unit, so that they wrap onto the next line together.
			std::string rml;
			const Json groups = m_groups.value(row.type, Json::array());
			// The output and channel controls side by side are a unit, which has the setting's width.
			const auto pairAt = [&shown](size_t index)
			{
				return index + 1 < shown.size() &&
					((shown[index] == "output" && shown[index + 1] == "midiChannel") ||
						(shown[index] == "midiChannel" && shown[index + 1] == "output"));
			};
			const auto pairRml = [this, &shown](size_t index)
			{
				return R"(<span class="output-group">)" + buttonRml(m_strings, shown[index]) +
					buttonRml(m_strings, shown[index + 1]) + "</span>";
			};
			for (size_t next = 0; next < shown.size();)
			{
				const size_t group = groupOf(groups, shown[next]);
				size_t end = next + 1;
				while (group != std::string::npos && end < shown.size() && groupOf(groups, shown[end]) == group)
					++end;
				if (end == next + 1 && pairAt(next) && group == std::string::npos &&
					groupOf(groups, shown[next + 1]) == std::string::npos)
				{
					rml += pairRml(next);
					next += 2;
					continue;
				}
				const bool together = end - next > 1;
				if (together)
					rml += R"(<span class="control-group">)";
				while (next < end)
				{
					const bool pair = next + 1 < end && pairAt(next);
					rml += pair ? pairRml(next) : buttonRml(m_strings, shown[next]);
					next += pair ? 2 : 1;
				}
				if (together)
					rml += "</span>";
			}
			if (controls->GetAttribute<Rml::String>("controls", "") != rml)
			{
				controls->SetAttribute("controls", rml);
				controls->SetInnerRML(rml);
				localize(*controls, m_strings); // the controls' help texts (#1869)
				Rml::ElementList withoutHelp;
				controls->QuerySelectorAll(withoutHelp, "[control]");
				for (Rml::Element* button : withoutHelp)
					if (!button->HasAttribute("help"))
						button->SetAttribute("help",
							m_strings.text(
								std::string("help.trackControl.") + button->GetAttribute<Rml::String>("control", "")));
			}
			const Json* channel = channelOf(row);
			Json pendingChannel;
			if (channel != nullptr)
			{
				pendingChannel = outputChannel(*channel);
				if (!pendingChannel.is_null())
					channel = &pendingChannel;
			}
			const std::vector<bool>& lanes = reading[row.id];
			const bool locked = lockedByFreeze(project, row.id);
			// A group's controls are in a span of their own.
			Rml::ElementList buttons;
			controls->QuerySelectorAll(buttons, "[control]");
			for (Rml::Element* button : buttons)
			{
				const auto name = button->GetAttribute<Rml::String>("control", "");
				// The output control alone has the width; beside the channel control, their unit has it, and the style
				// sheets give the output control what the channel control leaves.
				if (name == "output" && outputWidth)
				{
					Rml::Element* parent = button->GetParentNode();
					setWidth(parent != nullptr && parent->IsClassSet("output-group") ? parent : button, *outputWidth);
				}
				if (name == "volume" || name == "pan")
				{
					showLevel(*button, row, channel, project);
					continue;
				}
				if (tempoField(name))
				{
					m_tempoFields.emplace_back(button->GetObserverPtr()); // fields, which showTempo fills
					continue;
				}
				if (name == "timeFormat")
				{
					widgets::fill(*button, timeFormatOptions(m_strings), track.value("timeFormat", std::string()));
					continue;
				}
				if (name == "timeOffset")
				{
					const std::optional<TimeFormat> format =
						timeFormatFromName(track.value("timeFormat", std::string()));
					const std::string text = format ? formatTime(*format, offsetSeconds(track, time), time) : "";
					if (button->GetAttribute<Rml::String>("value", "") != text)
						button->SetAttribute("value", text);
					continue;
				}
				if (name == "setTimeOffset" || name == "addPositionMarker" || name == "addCycleMarker" ||
					name == "arrangerEditor")
					continue;
				// Channel Configuration (reference manual p. 209): shows the channel's count, and only a mono or
				// stereo channel switches.
				if (name == "channelConfiguration")
				{
					const std::string format = channel != nullptr ? channel->value("format", std::string()) : "";
					const bool switchable = format == "mono" || format == "stereo";
					std::string text = format;
					if (format == "mono")
						text = "1";
					else if (format == "stereo")
						text = "2";
					if (button->GetInnerRML() != text)
						button->SetInnerRML(text);
					if (switchable == button->HasAttribute("disabled"))
					{
						if (switchable)
							button->RemoveAttribute("disabled");
						else
							button->SetAttribute("disabled", "");
					}
					continue;
				}
				if (markerMenu(name))
				{
					widgets::fill(*button, markerOptions(m_strings, markers, row.id, name), "");
					widgets::markUserOptions(*button);
					continue;
				}
				if (name == "signatureOptions")
				{
					// The click pattern items and Process Bars Dialog (reference manual pp. 163-164).
					widgets::fill(*button,
						{{"", m_strings.text("trackList.options")},
							{"copyClickPattern", m_strings.text("trackList.copyClickPattern")},
							{"pasteClickPattern", m_strings.text("trackList.pasteClickPattern")},
							{"applyClickPattern", m_strings.text("trackList.applyClickPattern")},
							{"resetClickPattern", m_strings.text("trackList.resetClickPattern")},
							{"showClickPatterns",
								track.value("showClickPatterns", false)
									? m_strings.text("trackList.hideClickPatterns")
									: m_strings.text("trackList.showClickPatterns")},
							{"processBars", m_strings.text("trackList.processBars")}},
						"");
					continue;
				}
				if (name == "midiChannel")
				{
					widgets::Options channels{{"any", m_strings.text("trackList.anyChannel")}};
					for (int number = 0; number < 16; ++number)
						channels.emplace_back(std::to_string(number), std::to_string(number + 1));
					const Json midiChannel = channel != nullptr ? channel->value("midiChannel", Json()) : Json();
					widgets::fill(*button, channels,
						midiChannel.is_number_integer() ? std::to_string(midiChannel.get<int>()) : "any");
					continue;
				}
				if (name == "output" && channel != nullptr)
				{
					widgets::Options choices = outputChoices(project, row.type, row.channel);
					if (!choices.empty())
						choices.front().second =
							m_strings.text(row.type == "midi" ? "addTrack.notConnected" : "addTrack.noBus");
					choices.insert(choices.end(), m_outputPorts.begin(), m_outputPorts.end());
					const std::string port = channel->value("midiPort", std::string());
					const std::string device = channel->value("device", std::string());
					if (!port.empty() &&
						std::none_of(
							choices.begin(), choices.end(), [&](const auto& choice) { return choice.first == port; }))
						choices.emplace_back(port, m_strings.text("trackList.outputUnavailable", {{"name", port}}));
					for (const auto& entry : m_devices.items())
						choices.emplace_back(
							"device:" + entry.key(), m_strings.text("trackList.outputDevice", {{"name", entry.key()}}));
					if (!device.empty() && !m_devices.contains(device))
						choices.emplace_back(
							"device:" + device, m_strings.text("trackList.outputNotInstalled", {{"name", device}}));
					std::string value = channel->at("output").dump();
					if (!port.empty())
						value = port;
					else if (channel->at("output") == 0 && !device.empty())
						value = "device:" + device;
					m_showingOutput = true;
					widgets::fill(*button, choices, value);
					widgets::markUserOptions(button, [](const std::string& optionValue) { return optionValue != "0"; });
					// Restoring the route inside the list's own Change needs SetSelection: SetValue alone
					// leaves the clicked option selected (as with Programs' No Program).
					if (auto* select = dynamic_cast<Rml::ElementFormControlSelect*>(button))
						for (int option = 0; option < select->GetNumOptions(); ++option)
							if (select->GetOption(option)->GetAttribute<Rml::String>("value", "") == value)
							{
								select->SetSelection(option);
								break;
							}
					m_showingOutput = false;
					continue;
				}
				const bool frozen = !track.value("frozen", Json()).is_null(); // offers no other sound
				if (name == "editInstrument" || name == "instrument")
				{
					const std::string loaded =
						channel != nullptr ? channel->value("instrument", std::string()) : std::string();
					if (name == "instrument")
					{
						widgets::fill(*button,
							m_instruments.instruments(m_strings.text("addTrack.noInstrument"), loaded), loaded,
							m_instruments.formats(m_strings));
						widgets::markUserOptions(*button);
					}
					setDisabled(*button, name == "instrument" ? frozen : loaded.empty());
					continue;
				}
				if (name == "program")
				{
					if (channel != nullptr && InstrumentChoices::external(*channel))
					{
						setDisabled(*button, !m_instruments.showPatches(*button, *channel, m_strings) || frozen);
					}
					else if (channel != nullptr && row.type == "instrument")
					{
						auto [programs, program] = m_instruments.programs(*channel);
						programs.front().second = m_strings.text("instrumentPanel.noProgram");
						widgets::fill(*button, programs, program);
						widgets::markUserOptions(
							button, [](const std::string& optionValue) { return optionValue != "none"; });
						setDisabled(*button, frozen);
					}
					else if (channel != nullptr)
					{
						midipatches::show(*button, m_devices, *channel, m_strings);
					}
					continue;
				}
				if (name == "arrangerChain")
				{
					widgets::Options chains;
					for (const Json& chain : arranger.at("chains"))
						chains.emplace_back(
							std::to_string(chain.at("id").get<uint64_t>()), chain.at("name").get<std::string>());
					widgets::fill(*button, chains, std::to_string(arranger.value("chain", uint64_t{0})));
					widgets::markUserOptions(*button);
					continue;
				}
				if (name == "arrangerItem" || name == "arrangerRepeat")
				{
					const std::string text = arrangerText(arranger, m_arrangerPlaying, name);
					if (button->GetAttribute<Rml::String>("value", "") != text)
						button->SetAttribute("value", text);
					continue;
				}
				if (name == "chordAudition")
				{
					// Select Track for Auditioning: the MIDI and instrument tracks.
					widgets::Options options = {{"0", m_strings.text("trackList.noTrack")}};
					for (const Json& each : tracks)
						if (each.at("type") == "midi" || each.at("type") == "instrument")
							options.emplace_back(
								std::to_string(each.at("id").get<uint64_t>()), each.at("name").get<std::string>());
					widgets::fill(
						*button, options, std::to_string(project.at("chords").value("audition", uint64_t{0})));
					widgets::markUserOptions(button, [](const std::string& optionValue) { return optionValue != "0"; });
					continue;
				}
				bool on = false;
				if (name == "timeBase")
					on = track.at("timeBase") == "linear";
				else if (name == "tempoTrack")
					on = project.value("tempoTrackActive", false);
				else if (name == "timeOffsetOn")
					on = track.value("timeOffsetOn", false);
				else if (name == "groupEditing")
					on = track.value("groupEditing", false);
				else if (name == "lock" || name == "signatureLock" || name == "tempoLock")
					on = track.value("lock", false);
				else if (name == "showThumbnails")
					on = track.value("showThumbnails", true);
				else if (name == "showFrameNumbers")
					on = track.value("showFrameNumbers", false);
				else if (name == "activateMarkerTrack")
					on = markers.active == row.id;
				else if (name == "arrangerMode")
					on = arranger.value("mode", false);
				else if (name == "read")
					on = !lanes.empty() && std::all_of(lanes.begin(), lanes.end(), [](bool read) { return read; });
				else if (name == "trim")
					on = track.value("trimAutomation", false);
				else if (name == "showLanes")
					on = m_display.lanesShown(row.id);
				else if (name == "editInPlace")
					on = m_display.inPlaceTracks().count(row.id) != 0;
				else
					on = switchedOn(row, track, name);
				bool defeated = channel != nullptr && channel->value("soloDefeat", false);
				// A click whose command is out shows what it sent: this read may be from before it (#1852).
				if (const PendingClick* pending = pendingClick(row.id, name))
				{
					on = pending->checked;
					defeated = pending->defeated;
				}
				setClass(*button, "checked", on);
				if (name == "solo")
				{
					const bool keepSelection = !m_selectOnSolo;
					if (keepSelection != button->HasAttribute("keepselection"))
					{
						if (keepSelection)
							button->SetAttribute("keepselection", "");
						else
							button->RemoveAttribute("keepselection");
					}
					setClass(*button, "defeated", defeated);
				}
				if (name == "write")
				{
					// Writing while a pass runs on one of the track's lanes, inverted while all of them are plugin
					// parameters (reference manual p. 871).
					bool writing = false;
					bool plugins = true;
					for (const Json& lane : project.at("automation"))
						if (lane.at("track") == row.id && m_writing.count(lane.at("id").get<uint64_t>()) != 0)
						{
							writing = true;
							plugins = plugins && lane.at("target").at("type") == "plugin";
						}
					setClass(*button, "writing", writing);
					setClass(*button, "writing-plugin", writing && plugins);
				}
				// Read needs automation lanes to read; a freeze locks Record Enable and Monitor (reference manual
				// p. 220).
				const bool disabled = (name == "read" && lanes.empty()) ||
					((name == "record" || name == "monitor") && locked) ||
					(name == "latencyCompensation" && (locked || (row.type != "midi" && row.type != "instrument")));
				if (disabled != button->HasAttribute("disabled"))
				{
					if (disabled)
						button->SetAttribute("disabled", "");
					else
						button->RemoveAttribute("disabled");
				}
			}
		}
		showInPlace();
		followTempo(); // the tempo field may have come or gone with the rows or the controls (#1338)
		showTempo();
		if (Rml::Context* context = m_view->GetContext())
			context->RequestNextUpdate(0);
	}

	void TrackList::showLevel(Rml::Element& slider, const Row& row, const Json* channel, const Json& project)
	{
		const auto name = slider.GetAttribute<Rml::String>("control", "");
		const bool midi = row.type == "midi";
		const bool isVolume = name == "volume";
		std::string param;
		if (midi)
			param = isVolume ? "midiVolume" : "midiPan";
		else
			param = isVolume ? "volume" : "pan";
		std::string low;
		std::string high;
		std::string fallback;
		std::string step;
		if (midi)
		{
			low = "0";
			high = "127";
			fallback = isVolume ? "127" : "64";
			step = "1";
		}
		else if (isVolume)
		{
			low = widgets::format(widgets::g_silence);
			high = widgets::format(project.value("maxVolume", 6.0F));
			fallback = "0";
			step = "0.1";
		}
		else
		{
			low = "-1";
			high = "1";
			fallback = "0";
			step = "0.01";
		}
		const auto set = [&slider](const char* key, const std::string& value)
		{
			if (slider.GetAttribute<Rml::String>(key, "") != value)
				slider.SetAttribute(key, value);
		};
		// A MIDI volume is a controller value; the others have the mixer faders' scale.
		if (isVolume)
		{
			set("scale", midi ? "" : "volume");
			set("unit", midi ? "" : "dB");
			set("decimals", midi ? "0" : "1");
		}
		set("min", low);
		set("max", high);
		set("default", fallback);
		set("step", step);
		const bool disabled = channel == nullptr;
		if (disabled != slider.HasAttribute("disabled"))
		{
			if (disabled)
				slider.SetAttribute("disabled", "");
			else
				slider.RemoveAttribute("disabled");
		}
		if (channel == nullptr)
			return;
		const Json given = m_binding.playing(*channel, param).value(param, Json());
		double number = 0.0;
		if (given.is_number())
			number = given.get<double>();
		else if (midi)
			number = isVolume ? 127.0 : 64.0;
		const std::string value = widgets::format(static_cast<float>(number));
		if (slider.GetAttribute<Rml::String>("value", "") != value &&
			!(slider.HasAttribute("value") && m_binding.sending(stepKey(m_stepOwner, row.channel, param))))
			slider.SetAttribute("value", value);
	}

	void TrackList::showInPlace()
	{
		m_inPlaceShown = m_display.inPlaceTracks();
		m_toolbarsShown = m_display.inPlaceToolbars();
		for (int i = 0; i < m_view->GetNumChildren() && static_cast<size_t>(i) < m_tracks.size(); ++i)
		{
			Rml::Element* element = m_view->GetChild(i);
			const uint64_t track = m_tracks[static_cast<size_t>(i)].id;
			const bool open = m_inPlaceShown.count(track) != 0;
			setClass(*element, "in-place", open);
			// The row hosts the in-place editor's keyboard and its controller lane headers at its right edge (#1766,
			// reference manual p. 1259), which the editor fills (ui::InPlaceEditors). The name and the controls keep
			// clear of them (keyeditor.rcss).
			for (const char* hostClass : {"track-keyboard", "track-lane-headers"})
			{
				const std::string selector = std::string(".") + hostClass;
				if (Rml::Element* host = element->QuerySelector(selector))
				{
					if (!open)
						element->RemoveChild(host);
				}
				else if (open)
				{
					const Rml::ElementPtr holder = element->GetOwnerDocument()->CreateElement("div");
					// keepselection: a press on a key or a lane's header is the editor's, not the row's to select.
					holder->SetInnerRML(std::string(R"(<div class=")") + hostClass + R"(" keepselection=""/>)");
					element->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
				}
			}
			if (Rml::Element* button = element->QuerySelector("button[control=editInPlace]"))
				setClass(*button, "checked", open);
			if (Rml::Element* triangle = element->QuerySelector(".in-place-toolbar-toggle"))
				setClass(*triangle, "checked", m_toolbarsShown.count(track) != 0);
		}
	}

	Rml::Element* TrackList::inPlaceKeyboard(uint64_t track) const
	{
		Rml::Element* row = rowElement(track);
		return row != nullptr ? row->QuerySelector(".track-keyboard") : nullptr;
	}

	Rml::Element* TrackList::inPlaceLaneHeaders(uint64_t track) const
	{
		Rml::Element* row = rowElement(track);
		return row != nullptr ? row->QuerySelector(".track-lane-headers") : nullptr;
	}

	const Json& TrackList::arranger() const
	{
		// The last arranger.changed, unless a project read handed on after it is newer.
		return m_arranger.is_object() && m_display.read() < m_arrangerHanded ? m_arranger
																			 : m_display.project().at("arranger");
	}

	void TrackList::followTransport(const Json& status)
	{
		m_playing = status.value("playing", false);
		// Current Item and Current Repeat (reference manual p. 164).
		if (Json arranger = status.value("arranger", Json::object()); arranger != m_arrangerPlaying)
		{
			m_arrangerPlaying = std::move(arranger);
			showState();
		}
		followTempo();
		showTempo();
	}

	void TrackList::followTempo()
	{
		if (!m_playing || !alive())
		{
			m_playback.reset();
			return;
		}
		// The watch runs showTempo once a frame: only watch while the list has a Current Tempo field (#1338).
		const bool hasField =
			std::any_of(m_tempoFields.begin(), m_tempoFields.end(), [](const Rml::ObserverPtr<Rml::Element>& field)
				{ return field && field->GetAttribute<Rml::String>("control", "") == "currentTempo"; });
		if (!hasField)
			m_playback.reset();
		else if (!m_playback)
			// While playing the display's cursor follows the playback position once a frame, without events; Current
			// Tempo follows it (#831). The display's own playback watch, made before this one, moves the cursor first.
			m_playback = m_binding.watch<double>(
				m_root.get(), [this] { return m_display.cursor(); }, [this](const double&) { return showTempo(); });
	}

	bool TrackList::showTempo()
	{
		const Json& project = m_display.project();
		if (!alive() || !project.is_object())
			return false;
		// The display reads its time context once per project answer: the frames of the playback watch must not
		// build one each (#1338), as the transport bar's tempo field doesn't.
		const TimeContext& context = m_display.time();
		const auto cursor = static_cast<int64_t>(std::llround(m_display.cursor() * context.sampleRate));
		const std::string tempo = tempoText(currentTempo(context, cursor));
		bool changed = false;
		for (const Rml::ObserverPtr<Rml::Element>& field : m_tempoFields)
		{
			auto* control = dynamic_cast<Rml::ElementFormControl*>(field.get());
			if (control == nullptr) // gone with its row
				continue;
			const bool typed = control->IsPseudoClassSet("focus"); // what is being typed stays
			const auto name = control->GetAttribute<Rml::String>("control", "");
			const char* limit = tempoLimit(name);
			std::string value = name == "tempoType" ? m_tempoType : tempo;
			if (limit != nullptr)
				value = tempoLimitText(project, limit);
			if (!typed && control->GetValue() != value)
			{
				m_showingTempo = true;
				control->SetValue(value);
				m_showingTempo = false;
				changed = true;
			}
		}
		return changed;
	}

	void TrackList::hide()
	{
		std::set<uint64_t> hidden;
		std::set<uint64_t> filtered; // by the track visibility and the track type filter, with the tracks in folders
		for (const Row& row : m_tracks)
		{
			if (m_filtered.count(row.id) != 0 || m_filteredTypes.count(row.type) != 0 ||
				filtered.count(row.parent) != 0)
				filtered.insert(row.id);
			if (filtered.count(row.id) != 0 ||
				(row.parent != 0 && (folded(row.parent) || hidden.count(row.parent) != 0)))
				hidden.insert(row.id);
		}
		// The list view hides the same rows by their expanded attributes, the track visibility's with .filtered.
		if (alive())
			for (int i = 0; i < m_view->GetNumChildren() && static_cast<size_t>(i) < m_tracks.size(); ++i)
			{
				Rml::Element* element = m_view->GetChild(i);
				element->SetClass("filtered", filtered.count(m_tracks[static_cast<size_t>(i)].id) != 0);
				const bool expanded = !folded(m_tracks[static_cast<size_t>(i)].id);
				if (expanded && !element->HasAttribute("expanded"))
					element->SetAttribute("expanded", "");
				else if (!expanded && element->HasAttribute("expanded"))
					element->RemoveAttribute("expanded");
			}
		m_display.setHiddenTracks(std::move(hidden));
		place();
	}

	void TrackList::place()
	{
		if (!alive())
			return;
		const std::vector<uint64_t>& lanes = m_display.laneTracks();
		const std::vector<double>& tops = m_display.laneTops();
		const double top = m_display.view().top;
		const double bottom = top + (m_rows->GetClientHeight() / dpRatio());
		std::vector<TrackMeters::Row> metered; // those in view
		for (size_t lane = 0; lane < lanes.size() && lane + 1 < tops.size(); ++lane)
		{
			Rml::Element* element = ownLane(lane) ? rowElement(lanes[lane]) : nullptr;
			if (element == nullptr)
				continue;
			// The row reaches down over its lanes (#99) and automation tracks' lanes (#121).
			const size_t end = rowEnd(lane);
			element->SetProperty(Rml::PropertyId::Height, dp(tops[end] - tops[lane]));
			const double ownHeight = tops[lane + 1] - tops[lane];
			setClass(*element, "picture-room", m_display.trackHeight(lanes[lane]) >= 2.0 * g_trackRow);
			if (Rml::Element* picture = element->QuerySelector(".track-picture"))
			{
				const double size = std::max(0.0, ownHeight - 6.0);
				picture->SetProperty(Rml::PropertyId::Width, dp(size));
				picture->SetProperty(Rml::PropertyId::Height, dp(size));
			}
			showLaneRows(*element, lane, end);
			showAutomationRows(*element, lane, end);
			if (Rml::Element* meter = element->QuerySelector(".track-meter"))
			{
				meter->SetProperty(Rml::PropertyId::Height, dp(tops[lane + 1] - tops[lane])); // the track's own lane's
				const Json* channel = tops[lane + 1] > top && tops[lane] < bottom
					? channelOf(m_tracks[m_index.at(lanes[lane])])
					: nullptr;
				if (channel != nullptr)
					metered.push_back({meter, channel});
			}
		}
		m_meters->show(metered);
		m_view->SetProperty(Rml::PropertyId::Top, dp(-top));
		m_rows->SetScrollTop(0.0F); // the list view's keys scroll it into view; the display scrolls it
	}

	bool TrackList::ownLane(size_t lane) const
	{
		return m_display.laneAutomation()[lane] == 0 && m_display.laneTakes()[lane] < 0;
	}

	size_t TrackList::rowEnd(size_t lane) const
	{
		size_t end = lane + 1;
		while (end < m_display.laneTracks().size() && !ownLane(end))
			++end;
		return end;
	}

	void TrackList::showLaneRows(Rml::Element& row, size_t lane, size_t end)
	{
		Rml::Element* rows = row.QuerySelector(".lane-rows");
		if (rows == nullptr)
			return;
		const std::vector<double>& tops = m_display.laneTops();
		const std::vector<int>& takes = m_display.laneTakes();
		const uint64_t track = m_display.laneTracks()[lane];
		if (Rml::Element* button = row.QuerySelector("button[control=showLanes]"))
			setClass(*button, "checked", m_display.lanesShown(track));
		size_t last = lane + 1; // past the last lane, where the automation tracks start
		std::string rml;
		for (; last < end && takes[last] >= 0; ++last)
			rml += R"(<div class="automation-row lane-row" keepselection="" take=")" + std::to_string(takes[last]) +
				R"("><span class="lane-name">)" +
				Rml::StringUtilities::EncodeRml(
					m_strings.text("trackList.lane", {{"number", std::to_string(takes[last] + 1)}})) +
				R"(</span><button class="toggle solo lane-solo" keepselection="" data-i18n-help="help.trackList.laneSolo")"
				R"( data-i18n-title="trackList.laneSolo" data-i18n="trackControls.soloShort">S</button></div>)";
		rows->SetProperty(Rml::PropertyId::Top, dp(tops[lane + 1] - tops[lane]));
		rows->SetProperty(Rml::PropertyId::Height, dp(tops[last] - tops[lane + 1]));
		if (rows->GetAttribute<Rml::String>("rows", "") != rml)
		{
			rows->SetAttribute("rows", rml);
			rows->SetInnerRML(rml);
			localize(*rows, m_strings);
		}
		const Json& json = m_display.project().at("tracks").at(m_index.at(track));
		const std::vector<int> solo = json.value("soloLanes", std::vector<int>());
		for (int i = 0; i < rows->GetNumChildren(); ++i)
		{
			Rml::Element* element = rows->GetChild(i);
			const size_t at = lane + 1 + static_cast<size_t>(i);
			element->SetProperty(Rml::PropertyId::Height, dp(tops[at + 1] - tops[at]));
			const PendingClick* pending = pendingClick(track, laneSolo(takes[at])); // #1852
			const bool on =
				pending != nullptr ? pending->checked : std::find(solo.begin(), solo.end(), takes[at]) != solo.end();
			if (Rml::Element* button = element->QuerySelector(".lane-solo"))
				setClass(*button, "checked", on);
			setClass(*element, "selected", m_selectedHeaders.count({track, takes[at]}) != 0);
		}
	}

	const Json* TrackList::laneOf(uint64_t lane) const
	{
		const Json& project = m_display.project();
		if (!project.is_object())
			return nullptr;
		for (const Json& json : project.at("automation"))
			if (json.at("id") == lane)
				return &json;
		return m_display.unaddedLane(lane);
	}

	const Json* TrackList::targetOf(const Json& lane) const
	{
		const Json* targets = m_display.automationTargets(lane.at("track").get<uint64_t>());
		if (targets != nullptr)
			for (const Json& target : *targets)
				if (target.at("target") == lane.at("target"))
					return &target;
		return nullptr;
	}

	void TrackList::showAutomationRows(Rml::Element& row, size_t lane, size_t end)
	{
		Rml::Element* toggle = row.QuerySelector(".automation-toggle");
		Rml::Element* rows = row.QuerySelector(".automation-rows"); // before .lane-rows
		if (toggle == nullptr || rows == nullptr)
			return;
		const std::vector<double>& tops = m_display.laneTops();
		const std::vector<uint64_t>& automation = m_display.laneAutomation();
		const uint64_t track = m_display.laneTracks()[lane];
		const double own = tops[lane + 1] - tops[lane];
		// The automation tracks come after the track's lanes (#99).
		size_t first = lane + 1;
		while (first < end && automation[first] == 0)
			++first;
		setClass(*toggle, "checked", m_display.automationShown(track));
		// In the lower left corner above the edge that sizes the track, so that the selection frame and the separator
		// stay whole; in rows too low for that (20 dp, the lowest), the gap's width above the lower edge.
		const double above = own - g_toggleSize - g_edge;
		toggle->SetProperty(Rml::PropertyId::Top, dp(above >= g_toggleGap ? above : own - g_toggleSize - g_toggleGap));
		rows->SetProperty(Rml::PropertyId::Top, dp(tops[first] - tops[lane]));
		// A row per automation track: its parameter, which opens the parameter selector, Read and Append.
		std::string rml;
		for (size_t i = first; i < end; ++i)
		{
			const Json* json = laneOf(automation[i]);
			const Json* target = json == nullptr ? nullptr : targetOf(*json);
			const std::string name = target != nullptr ? target->at("name").get<std::string>() : "";
			rml += R"(<div class="automation-row" lane=")" + std::to_string(automation[i]) +
				R"("><button class="automation-parameter" menu="automation-parameter-menu" )"
				R"(data-i18n-help="help.trackList.automationParameter")"
				R"( data-i18n-title="trackList.automationParameter" title="Parameter">)"
				R"(<span data-i18n-user="">)" +
				Rml::StringUtilities::EncodeRml(name) +
				R"(</span></button><button class="toggle automation-read" automation-control="read" )"
				R"(data-i18n-help="help.trackList.automationRead" data-i18n-title="automation.read")"
				R"( title="Read Automation">)"
				R"(<svg class="icon" src="../icons/track-read-automation.svg"/></button>)"
				R"(<button class="toggle automation-write" automation-control="write" )"
				R"(data-i18n-help="help.trackList.automationWrite" data-i18n-title="automation.write")"
				R"( title="Write Automation">)"
				R"(<svg class="icon" src="../icons/track-write-automation.svg"/></button>)"
				R"(<button class="automation-append icon-only" automation-control="append" )"
				R"(data-i18n-help="help.trackList.automationAppend")"
				R"( data-i18n-title="trackList.automationAppend" title="Append Automation Track">)"
				R"(<svg class="icon" src="../icons/general-add.svg"/></button>)"
				R"(<span class="automation-delta" data-i18n-help="help.trackList.automationDelta" )"
				R"(data-i18n-title="trackList.automationDelta" title="Deviation from the automated value"></span></div>)";
		}
		if (rows->GetAttribute<Rml::String>("rows", "") != rml)
		{
			rows->SetAttribute("rows", rml);
			rows->SetInnerRML(rml);
			localize(*rows, m_strings); // the automation rows' help texts (#1869)
		}
		for (int i = 0; i < rows->GetNumChildren(); ++i)
		{
			Rml::Element* element = rows->GetChild(i);
			const size_t at = first + static_cast<size_t>(i);
			element->SetProperty(Rml::PropertyId::Height, dp(tops[at + 1] - tops[at]));
			setClass(*element, "selected", m_selectedLanes.count(automation[at]) != 0);
			const Json* json = laneOf(automation[at]);
			if (Rml::Element* read = element->QuerySelector(".automation-read"); read != nullptr && json != nullptr)
			{
				const PendingClick* pending = pendingClick(automation[at], "laneRead"); // #1852
				setClass(*read, "checked", pending != nullptr ? pending->checked : json->at("read").get<bool>());
			}
			if (Rml::Element* write = element->QuerySelector(".automation-write"); write != nullptr && json != nullptr)
			{
				const PendingClick* pending = pendingClick(automation[at], "laneWrite");
				setClass(*write, "checked", pending != nullptr ? pending->checked : json->value("write", false));
				setClass(*write, "writing", m_writing.count(automation[at]) != 0);
			}
			// The automation track turns red while it is written, and its delta indicator shows how far the new value
			// is from the previously automated one (reference manual p. 872).
			const bool writing = m_writing.count(automation[at]) != 0;
			setClass(*element, "writing", writing);
			if (Rml::Element* delta = element->QuerySelector(".automation-delta"))
			{
				const auto found = m_writingDeltas.find(automation[at]);
				const bool shown = writing && found != m_writingDeltas.end() && json != nullptr;
				setClass(*delta, "hidden", !shown);
				if (shown)
				{
					const std::string type = json->at("target").value("type", std::string());
					const bool decibels = type == "volume" || type == "sendLevel";
					char number[32];
					std::snprintf(number, sizeof(number), decibels ? "%+.1f" : "%+.2f", found->second);
					const std::string text = decibels
						? m_strings.text("trackList.automationDeltaDb", {{"value", std::string(number)}})
						: std::string(number);
					if (delta->GetInnerRML() != text)
						delta->SetInnerRML(text);
				}
			}
		}
	}

	// The selected audio, instrument and MIDI tracks, which the track version commands work on.
	std::vector<uint64_t> TrackList::versioned() const
	{
		std::vector<uint64_t> tracks;
		for (const uint64_t track : selection())
			if (hasVersions(m_tracks[m_index.at(track)].type))
				tracks.push_back(track);
		return tracks;
	}

	bool TrackList::selectsVersions() const
	{
		return !versioned().empty();
	}

	void TrackList::showVersions()
	{
		const std::vector<uint64_t> tracks = versioned();
		std::string rml;
		if (!tracks.empty())
			rml = versionItems(m_display.project().at("tracks").at(m_index.at(tracks.front())));
		if (m_versionMenu != nullptr && rml != m_versionRml)
		{
			m_versionRml = rml;
			m_versionMenu->SetInnerRML(rml);
		}
	}

	void TrackList::versionEvent(Rml::Event& event)
	{
		const Rml::Element* item = event.GetTargetElement();
		while (item != nullptr && item != m_versionMenu && !item->HasAttribute("version"))
			item = item->GetParentNode();
		const std::vector<uint64_t> tracks = versioned();
		if (item == nullptr || item == m_versionMenu || tracks.empty())
			return;
		m_binding.send(
			"trackVersion.activate", {{"tracks", tracks}, {"version", item->GetAttribute<int>("version", 1)}});
	}

	// Filled before the arrow's click opens the menu, so that it shows the track's versions as they are then.
	void TrackList::openVersionsMenu(uint64_t track)
	{
		if (m_versionsMenu == nullptr || !alive() || m_index.count(track) == 0)
			return;
		// Its functions work on the selected tracks, so the track the arrow belongs to is one of them; a selection
		// that already has it stays, so that they work on them all (reference manual p. 234).
		const std::vector<uint64_t> selected = selection();
		if (std::find(selected.begin(), selected.end(), track) == selected.end())
			select({track});
		const Json& json = m_display.project().at("tracks").at(m_index.at(track));
		std::string rml = versionItems(json);
		const std::string only = json.at("versions").size() > 1 ? std::string() : std::string(" disabled");
		rml +=
			R"(<menuseparator/>)"
			R"(<menuitem versions-action="trackVersions.new" data-i18n="menu.project.newVersion">New Version</menuitem>)"
			R"(<menuitem versions-action="trackVersions.duplicate" data-i18n="menu.project.duplicateVersion">Duplicate Version</menuitem>)"
			R"(<menuitem versions-action="trackVersions.rename" data-i18n="menu.project.renameVersion">Rename Version</menuitem>)"
			R"(<menuitem versions-action="trackVersions.remove")" +
			only +
			R"( data-i18n="menu.project.deleteVersion">Delete Version</menuitem>)"
			R"(<menuseparator/>)"
			R"(<menuitem versions-action="trackVersions.selectSameId" )"
			R"(data-i18n="menu.project.selectTracksWithSameVersionId">Select Tracks with Same Version ID</menuitem>)"
			R"(<menuitem versions-action="showVersionName")" +
			std::string(m_showVersionName ? " checked" : "") +
			R"( data-i18n="versions.showVersionName">Show Version Name in Track List</menuitem>)";
		m_versionsMenu->SetInnerRML(rml);
		localize(*m_versionsMenu, m_strings);
	}

	void TrackList::versionsMenuEvent(Rml::Event& event)
	{
		const Rml::Element* item = event.GetTargetElement();
		while (item != nullptr && item != m_versionsMenu && !item->HasAttribute("version") &&
			!item->HasAttribute("versions-action"))
			item = item->GetParentNode();
		if (item == nullptr || item == m_versionsMenu || item->HasAttribute("disabled"))
			return;
		if (item->HasAttribute("version"))
		{
			if (const std::vector<uint64_t> tracks = versioned(); !tracks.empty())
				m_binding.send(
					"trackVersion.activate", {{"tracks", tracks}, {"version", item->GetAttribute<int>("version", 1)}});
			return;
		}
		const auto action = item->GetAttribute<Rml::String>("versions-action", "");
		if (action == "showVersionName")
			m_binding.send("settings.set", {{"key", "ui.showVersionName"}, {"value", !m_showVersionName}});
		else if (const auto found = m_actions.find(action); found != m_actions.end())
			found->second();
	}

	void TrackList::openRenameDialog()
	{
		const std::vector<uint64_t> tracks = versioned();
		if (m_renameDialog || tracks.empty() || !alive())
			return;
		const std::string path = std::filesystem::u8path(m_root->GetOwnerDocument()->GetSourceURL())
									 .replace_filename("rename-version.rml")
									 .generic_u8string();
		Rml::ElementDocument* dialog = m_root->GetContext()->LoadDocument(path);
		if (dialog == nullptr)
		{
			logging::warning("The track list can't open the dialog {}", path);
			return;
		}
		// The name of the first selected track's active version, which typing replaces.
		if (auto* field = dynamic_cast<Rml::ElementFormControlInput*>(dialog->GetElementById("rename-version-name")))
		{
			const Json& track = m_display.project().at("tracks").at(m_index.at(tracks.front()));
			for (const Json& version : track.at("versions"))
				if (version.at("id") == track.at("activeVersion"))
					field->SetValue(version.at("name").get<std::string>());
			field->Focus();
			field->Select();
		}
		m_renameDialog = dialog->GetObserverPtr();
		dialog->AddEventListener(g_dialogCloseEvent, this);
		dialog->Show(Rml::ModalFlag::Modal);
	}

	void TrackList::closedRenameDialog(Rml::Event& event)
	{
		if (event.GetType() != g_dialogCloseEvent)
			return;
		Rml::Element* dialog = m_renameDialog.get();
		dialog->RemoveEventListener(g_dialogCloseEvent, this);
		m_renameDialog.reset();
		const auto* field = dynamic_cast<Rml::ElementFormControl*>(dialog->GetElementById("rename-version-name"));
		const std::vector<uint64_t> tracks = versioned();
		if (event.GetParameter<Rml::String>("result", "") != "ok" || field == nullptr || tracks.empty() || !alive())
			return;
		if (const Rml::String name = field->GetValue(); !name.empty())
			m_binding.send("trackVersion.set", {{"tracks", tracks}, {"name", name}});
	}

	void TrackList::openParameters(uint64_t lane)
	{
		const Json* json = laneOf(lane);
		if (m_parameterMenu == nullptr || json == nullptr)
			return;
		// The functions at once, the parameters once automationLane.targets is in.
		const Json* known = m_display.automationTargets(json->at("track").get<uint64_t>());
		const Json targets = known != nullptr ? *known : Json::array();
		m_parameterLane = lane;
		// Freeze Trim (reference manual p. 889): the lane's trim curve goes into its curve, when it keeps one.
		const bool trimmable = m_display.unaddedLane(lane) == nullptr && !json->value("trim", Json::array()).empty();
		const auto encode = [](const std::string& text) { return Rml::StringUtilities::EncodeRml(text); };
		std::string rml = R"(<input type="text" class="automation-search" placeholder=")" +
			encode(m_strings.text("trackList.search")) + R"("/>)" + R"(<menuitem automation-function="remove">)" +
			encode(m_strings.text("trackList.removeParameter")) +
			R"(</menuitem><menuitem automation-function="removeUnused">)" +
			encode(m_strings.text("trackList.removeUnusedParameters")) + "</menuitem>" +
			R"(<menuitem automation-function="freezeTrim")";
		if (!trimmable)
			rml += R"( disabled="")";
		rml += ">" + encode(m_strings.text("automationPanel.freezeTrim")) + "</menuitem>";
		if (json->at("target").at("type") == "plugin")
			if (const Json* target = targetOf(*json))
				rml += R"(<menuitem automation-function="onlyPlugin">)" +
					localizedRml(
						m_strings, "trackList.onlyPlugin", {{"name", target->at("group").get<std::string>()}}) +
					"</menuitem>";
		rml += "<menuseparator/>";
		// The most recently touched parameters come first (reference manual p. 880, #123).
		const auto track = json->at("track").get<uint64_t>();
		std::vector<size_t> order;
		for (const Json& touched : m_display.touchedTargets(track))
			for (size_t i = 0; i < targets.size(); ++i)
				if (targets.at(i).at("target") == touched && std::find(order.begin(), order.end(), i) == order.end())
				{
					order.push_back(i);
					break;
				}
		for (size_t i = 0; i < targets.size(); ++i)
			if (std::find(order.begin(), order.end(), i) == order.end())
				order.push_back(i);
		for (const size_t index : order)
		{
			const Json& target = targets.at(index);
			rml += R"(<menuitem class="automation-target)" +
				std::string(target.at("target") == json->at("target") ? " checked" : "") + R"(" target-index=")" +
				std::to_string(index) + R"(" data-i18n-user="">)" + encode(parameterName(target)) + "</menuitem>";
		}
		m_parameterMenu->SetInnerRML(rml);
	}

	void TrackList::parameterEvent(Rml::Event& event)
	{
		const Rml::Element* target = event.GetTargetElement();
		const Json* json = laneOf(m_parameterLane);
		if (json == nullptr || target == nullptr)
			return;
		const auto track = json->at("track").get<uint64_t>();
		if (event.GetId() == Rml::EventId::Change && target->IsClassSet("automation-search"))
		{
			// The search narrows the parameters to those whose name has the text, in any case.
			// Matched against the names, not the items' RML, where & < > are entities.
			const std::string search = text::asciiLower(target->GetAttribute<Rml::String>("value", ""));
			const Json* targets = m_display.automationTargets(track);
			for (int i = 0; i < m_parameterMenu->GetNumChildren(); ++i)
				if (Rml::Element* item = m_parameterMenu->GetChild(i); item->IsClassSet("automation-target"))
				{
					const auto index = static_cast<size_t>(item->GetAttribute<int>("target-index", 0));
					const std::string name =
						targets != nullptr && index < targets->size() ? parameterName(targets->at(index)) : "";
					setClass(*item, "hidden", text::asciiLower(name).find(search) == std::string::npos);
				}
			return;
		}
		if (event.GetId() != Rml::EventId::Click)
			return;
		const Rml::Element* item = target->GetTagName() == "menuitem" ? target : target->Closest("menuitem");
		if (item == nullptr)
			return;
		const auto function = item->GetAttribute<Rml::String>("automation-function", "");
		if (!function.empty() && item->HasAttribute("disabled"))
			return;
		if (function == "remove") // with its points, and the automation track closes (reference manual p. 878)
		{
			m_display.removeAutomationLane(m_parameterLane);
		}
		else if (function == "removeUnused")
		{
			m_display.removeUnusedAutomation(track);
		}
		else if (function == "freezeTrim")
		{
			// Freeze Trim of this parameter (reference manual p. 889), in one undo step.
			if (const Json* lane = laneOf(m_parameterLane);
				lane != nullptr && m_display.unaddedLane(m_parameterLane) == nullptr)
				m_binding.send("automation.freezeTrim", {{"lane", lane->at("id")}});
		}
		else if (function == "onlyPlugin")
		{
			m_display.showOnlyPlugin(m_parameterLane);
		}
		else if (item->HasAttribute("target-index"))
		{
			if (const Json* targets = m_display.automationTargets(track))
			{
				const auto index = item->GetAttribute<int>("target-index", 0);
				if (index >= 0 && static_cast<size_t>(index) < targets->size())
					m_display.setAutomationTarget(
						m_parameterLane, targets->at(static_cast<size_t>(index)).at("target"));
			}
		}
	}

	const TrackList::Row* TrackList::rowOf(Rml::Element* element) const
	{
		for (; element != nullptr && element != m_view; element = element->GetParentNode())
			if (element->GetTagName() == "listitem")
			{
				const auto id = static_cast<uint64_t>(element->GetAttribute<double>("value", 0.0));
				const auto found = m_index.find(id);
				return found == m_index.end() ? nullptr : &m_tracks[found->second];
			}
		return nullptr;
	}

	Rml::Element* TrackList::rowElement(uint64_t track) const
	{
		const auto found = m_index.find(track);
		if (!alive() || found == m_index.end() || static_cast<int>(found->second) >= m_view->GetNumChildren())
			return nullptr;
		return m_view->GetChild(static_cast<int>(found->second));
	}

	void TrackList::ProcessEvent(Rml::Event& event)
	{
		if (m_removeDialog && event.GetCurrentElement() == m_removeDialog.get())
		{
			closedRemoveDialog(event);
			return;
		}
		if (m_chordDialog && event.GetCurrentElement() == m_chordDialog.get())
		{
			closedChordDialog(event);
			return;
		}
		if (m_renameDialog && event.GetCurrentElement() == m_renameDialog.get())
		{
			closedRenameDialog(event);
			return;
		}
		if (m_renderDialog && event.GetCurrentElement() == m_renderDialog.get())
		{
			closedRenderDialog(event);
			return;
		}
		if (!alive())
			return;
		if (m_parameterMenu != nullptr && event.GetCurrentElement() == m_parameterMenu)
		{
			parameterEvent(event);
			return;
		}
		if (m_versionMenu != nullptr && event.GetCurrentElement() == m_versionMenu)
		{
			versionEvent(event);
			return;
		}
		if (m_versionsMenu != nullptr && event.GetCurrentElement() == m_versionsMenu)
		{
			versionsMenuEvent(event);
			return;
		}
		if (m_presetsMenu != nullptr && event.GetCurrentElement() == m_presetsMenu)
		{
			presetsMenuEvent(event);
			return;
		}
		Rml::Element* target = event.GetTargetElement();
		if (event.GetId() == Rml::EventId::Mousedown || event.GetId() == Rml::EventId::Keydown)
			m_shiftAlt = held(event, "shift_key") && held(event, "alt_key");
		// A list sends a Change for each option the arrow keys move over: only a click on an option chooses at once.
		if (event.GetId() == Rml::EventId::Mousedown || event.GetId() == Rml::EventId::Keydown)
			m_signatureOptionPressed = event.GetId() == Rml::EventId::Mousedown && target != nullptr &&
				(target->GetTagName() == "option" || target->Closest("option") != nullptr) &&
				target->Closest("select[control=signatureOptions]") != nullptr;
		// A click on the option the arrow keys left the list on would not change its value, so it sends no Change: it
		// shows its name first, as on Blur, and the click then chooses the option.
		if (event.GetId() == Rml::EventId::Mousedown && m_signatureOptionPressed && target != nullptr)
			if (const Rml::Element* option = target->GetTagName() == "option" ? target : target->Closest("option"))
				if (auto* list =
						dynamic_cast<Rml::ElementFormControl*>(target->Closest("select[control=signatureOptions]"));
					list != nullptr && list->GetValue() == option->GetAttribute<Rml::String>("value", ""))
					list->SetValue("");
		// Reselecting the current option emits no Change, but must still route the other selected MIDI tracks.
		if (event.GetId() == Rml::EventId::Mousedown && m_shiftAlt && event.GetParameter<int>("button", 0) == 0 &&
			target != nullptr)
			if (const Rml::Element* option = target->GetTagName() == "option" ? target : target->Closest("option");
				option != nullptr && option->HasAttribute("selected"))
				if (Rml::Element* select = option->Closest("select[control=output]"))
					outputChange(*select, option->GetAttribute<Rml::String>("value", "0"));
		// The automation tracks' rows and Show/Hide Automation (#121).
		const auto automationLane = [this](Rml::Element* element) { return laneAt(element); };
		const auto closest = [this](Rml::Element* element, const char* name)
		{
			for (; element != nullptr && element != m_view; element = element->GetParentNode())
				if (element->IsClassSet(name))
					return element;
			return static_cast<Rml::Element*>(nullptr);
		};
		if (event.GetId() == Rml::EventId::Mousedown && closest(target, "automation-parameter") != nullptr)
			openParameters(automationLane(target)); // before its click opens the menu
		if (event.GetId() == Rml::EventId::Mousedown && closest(target, "track-versions-toggle") != nullptr)
			if (const Row* row = rowOf(target))
				openVersionsMenu(row->id); // before its click opens the menu
		if (event.GetId() == Rml::EventId::Click)
		{
			if (closest(target, "in-place-toolbar-toggle") != nullptr)
			{
				if (const Row* row = rowOf(target))
					m_display.showInPlaceToolbar(row->id, !m_display.inPlaceToolbarShown(row->id));
				return;
			}
			if (closest(target, "automation-toggle") != nullptr)
			{
				if (const Row* row = rowOf(target))
					m_display.showAutomation(row->id, !m_display.automationShown(row->id));
				return;
			}
			if (Rml::Element* button = closest(target, "automation-read"))
			{
				// From what the button shows, which shows it at once (#1852); an unadded lane has nothing to read.
				if (const Json* lane = laneOf(automationLane(button));
					lane != nullptr && m_display.unaddedLane(automationLane(button)) == nullptr)
				{
					const bool read = !button->IsClassSet("checked");
					const auto id = lane->at("id").get<uint64_t>();
					m_binding.send(
						"automationLane.set", {{"lane", id}, {"read", read}}, showClick(*button, id, "laneRead", read));
				}
				return;
			}
			if (Rml::Element* button = closest(target, "automation-write"))
			{
				// As Read; an unadded lane has nothing to write into.
				if (const Json* lane = laneOf(automationLane(button));
					lane != nullptr && m_display.unaddedLane(automationLane(button)) == nullptr)
				{
					const auto id = lane->at("id").get<uint64_t>();
					// While it writes, a click is the punch out, and write stays on (reference manual p. 885).
					if (button->IsClassSet("writing"))
					{
						m_binding.send("automation.punchOut", {{"lane", id}});
						return;
					}
					const bool write = !button->IsClassSet("checked");
					m_binding.send("automationLane.set", {{"lane", id}, {"write", write}},
						showClick(*button, id, "laneWrite", write));
				}
				return;
			}
			if (Rml::Element* button = closest(target, "lane-solo"))
			{
				const Row* row = rowOf(button);
				if (row == nullptr)
					return;
				// The lanes whose buttons show Solo, as this click leaves them.
				const int take = button->GetParentNode()->GetAttribute<int>("take", 0);
				const bool on = !button->IsClassSet("checked");
				Json lanes = Json::array();
				const Rml::Element* rows = button->GetParentNode()->GetParentNode();
				for (int i = 0; i < rows->GetNumChildren(); ++i)
				{
					Rml::Element* lane = rows->GetChild(i);
					const int each = lane->GetAttribute<int>("take", 0);
					const Rml::Element* solo = lane->QuerySelector(".lane-solo");
					if (each == take ? on : solo != nullptr && solo->IsClassSet("checked"))
						lanes.push_back(each);
				}
				m_binding.send("track.set", {{"track", row->id}, {"soloLanes", std::move(lanes)}},
					showClick(*button, row->id, laneSolo(take), on));
				return;
			}
			if (Rml::Element* button = closest(target, "automation-append"))
			{
				// The new automation track can show at once, which builds the rows again and so deletes the button:
				// the click goes no further (#1918).
				event.StopPropagation();
				if (const Row* row = rowOf(button))
					m_display.appendAutomation(row->id);
				return;
			}
		}
		switch (event.GetId())
		{
		case Rml::EventId::Mousedown:
			mouseDown(event);
			break;
		case Rml::EventId::Mousemove:
			mouseMove(event);
			break;
		case Rml::EventId::Mouseup:
			mouseUp(event);
			break;
		case Rml::EventId::Click:
			if (target->IsClassSet("track-clip"))
				m_meters->resetClips();
			for (Rml::Element* element = target; element != nullptr && element != m_view;
				element = element->GetParentNode())
				if (element->HasAttribute("control"))
				{
					if (const Row* row = rowOf(element); row != nullptr && !element->HasAttribute("disabled"))
						control(*element, *row, element->GetAttribute<Rml::String>("control", ""),
							held(event, "ctrl_key") || held(event, "meta_key"),
							held(event, "alt_key") || m_soloHold.held(*element), held(event, "shift_key"));
					break;
				}
			break;
		case Rml::EventId::Dblclick:
			if (target == m_root.get() || target == m_rows || target == m_view)
				addTrack(); // the empty area below the tracks
			if (Rml::Element* picture = closest(target, "track-picture"))
			{
				if (const Row* row = rowOf(picture); row != nullptr && m_onChoosePicture)
					m_onChoosePicture(*picture, row->id);
				break;
			}
			for (Rml::Element* element = target; element != nullptr && element != m_view;
				element = element->GetParentNode())
				if (element->IsClassSet("track-name"))
				{
					if (const Row* row = rowOf(element))
						rename(row->id);
					break;
				}
			break;
		case Rml::EventId::Mousescroll:
			m_display.scrollVertically(
				m_display.view().top + (event.GetParameter<float>("wheel_delta_y", 0.0F) * g_trackHeight));
			event.StopPropagation();
			break;
		case Rml::EventId::Keydown:
		{
			const auto key = event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN);
			if (m_renaming != 0 && target != nullptr && target->GetTagName() == "input")
			{
				if (key == Rml::Input::KI_RETURN || key == Rml::Input::KI_NUMPADENTER || key == Rml::Input::KI_ESCAPE)
				{
					finishRename(key != Rml::Input::KI_ESCAPE);
					event.StopPropagation();
				}
			}
			else if ((key == Rml::Input::KI_UP || key == Rml::Input::KI_DOWN) && inside(target, m_view) &&
				target->GetTagName() != "input" && !inSelect(target) && !held(event, "shift_key") &&
				!held(event, "ctrl_key") && !held(event, "alt_key") && !held(event, "meta_key"))
			{
				// Up and Down in the list step the tracks as their key commands do (a drop-down list keeps them),
				// selecting the first event on the track too; Shift extends the list view's selection.
				step(key == Rml::Input::KI_UP ? -1 : 1);
				event.StopPropagation();
			}
			break;
		}
		case Rml::EventId::Blur:
			if (m_renaming != 0 && target != nullptr && target->GetTagName() == "input")
				finishRename(true);
			// Signature Track Options closed without a choice shows its name again: the option the arrow keys left it
			// on would else not change its value when clicked, and a click on the header would run it.
			else if (auto* list = dynamic_cast<Rml::ElementFormControl*>(target);
				list != nullptr && list->GetAttribute<Rml::String>("control", "") == "signatureOptions")
				list->SetValue("");
			break;
		case Rml::EventId::Change:
			// The tempo track's fields; Enter in the name being typed; the selection, which the keys may have moved
			// out of view.
			if (target != nullptr && target->HasAttribute("control"))
			{
				if (!m_showingTempo)
					tempoChanged(*target, event);
				sliderChange(*target, event);
				rulerChange(*target, event.GetParameter<Rml::String>("value", ""));
				midiChannelChange(*target, event.GetParameter<Rml::String>("value", ""));
				outputChange(*target, event.GetParameter<Rml::String>("value", ""));
				programChange(*target, event.GetParameter<Rml::String>("value", ""));
				instrumentChange(*target, event.GetParameter<Rml::String>("value", ""));
				markerChange(*target, event.GetParameter<Rml::String>("value", ""));
				if (m_signatureOptionPressed)
					signatureOption(*target, event.GetParameter<Rml::String>("value", ""));
				// Select Track for Auditioning and Select Active Arranger Chain: a track's or chain's ID.
				const Json& project = m_display.project();
				const auto control = target->GetAttribute<Rml::String>("control", "");
				const auto chosen = static_cast<uint64_t>(
					std::strtoull(event.GetParameter<Rml::String>("value", "0").c_str(), nullptr, 10));
				if (control == "chordAudition" && project.is_object() &&
					project.at("chords").value("audition", uint64_t{0}) != chosen)
					m_binding.send("chord.setTrack", {{"audition", chosen}});
				if (control == "arrangerChain" && project.is_object() && chosen != 0 &&
					arranger().value("chain", uint64_t{0}) != chosen)
					m_binding.send("arranger.setMode", {{"chain", chosen}});
			}
			else if (m_renaming != 0 && target != nullptr && target->GetTagName() == "input" &&
				event.GetParameter<bool>("linebreak", false))
			{
				finishRename(true);
			}
			else if (target == m_view)
			{
				m_added.clear(); // the user selected something else
				if (const std::vector<uint64_t> tracks = selectedRows(); !tracks.empty())
					reveal(tracks.front());
				showVersions();
				if (m_onSelected)
					m_onSelected();
			}
			break;
		default:
			if (event.GetType() == g_treeToggleEvent && target == m_view)
			{
				const auto id = static_cast<uint64_t>(
					std::strtoull(event.GetParameter<Rml::String>("value", "").c_str(), nullptr, 10));
				setFolded(id, !event.GetParameter<bool>("expanded", true));
			}
			break;
		}
	}

	void TrackList::tempoChanged(Rml::Element& field, const Rml::Event& event)
	{
		const auto name = field.GetAttribute<Rml::String>("control", "");
		const auto value = event.GetParameter<Rml::String>("value", "");
		if (name == "tempoType" && value != m_tempoType && !value.empty())
		{
			m_tempoType = value;
			m_binding.send("settings.set", {{"key", "editing.tempoType"}, {"value", value}});
			return;
		}
		// A visible tempo limit typed, on Enter: the field shows the project's again, which the change updates.
		if (const char* limit = tempoLimit(name); limit != nullptr && event.GetParameter<bool>("linebreak", false))
		{
			if (const auto limits = tempoLimitParameters(limit, value))
				m_binding.send("tempo.setLimits", *limits);
			field.Blur();
			showTempo();
			return;
		}
		// Current Tempo: a tempo typed, on Enter.
		const Json& project = m_display.project();
		if (name != "currentTempo" || !event.GetParameter<bool>("linebreak", false) || !project.is_object())
			return;
		char* end = nullptr;
		const double bpm = std::strtod(value.c_str(), &end);
		const TimeContext context = projectTime(project, m_userFrames.framesPerSecond());
		const auto cursor = static_cast<int64_t>(std::llround(m_display.cursor() * context.sampleRate));
		if (end != value.c_str() && bpm >= time::g_minBpm && bpm <= time::g_maxBpm)
		{
			const auto [command, parameters] =
				currentTempoCommand(context, project.value("tempoTrackActive", false), cursor, bpm);
			m_binding.send(command, parameters);
		}
		// Enter ends the typing: the field shows Current Tempo again, which the change updates, and what isn't a tempo
		// goes.
		field.Blur();
		showTempo();
	}

	void TrackList::control(
		Rml::Element& button, const Row& row, const std::string& name, bool exclusive, bool defeat, bool shift)
	{
		if (tempoField(name) || name == "midiChannel" || name == "program" || name == "instrument" ||
			name == "output" || name == "signatureOptions" || markerMenu(name))
		{
			// Signature Track Options chooses the option it closes on, with this click or Enter, which clicks it.
			if (auto* list = dynamic_cast<Rml::ElementFormControlSelect*>(&button);
				list != nullptr && name == "signatureOptions" && !list->IsSelectBoxVisible())
				signatureOption(button, list->GetValue());
			return; // fields and lists, which change
		}
		if (name == "addPositionMarker")
		{
			m_binding.send("marker.add", {{"track", row.id}});
			return;
		}
		if (name == "addCycleMarker")
		{
			// With Shift its name opens to type (reference manual p. 425).
			m_binding.send("marker.add", {{"type", "cycle"}, {"track", row.id}},
				[this, shift, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (!alive.expired() && result.ok() && shift && m_onMarker)
						m_onMarker(result.value.at("marker").at("id").get<uint64_t>(), true);
				});
			return;
		}
		if (name == "setTimeOffset")
		{
			m_binding.send("track.set", {{"track", row.id}, {"timeOffset", "cursor"}});
			return;
		}
		// Channel Configuration (reference manual p. 209): switches the channel between mono and stereo.
		if (name == "channelConfiguration")
		{
			if (row.channel != 0)
				m_binding.send("channel.switchMonoStereo", {{"channel", row.channel}});
			return;
		}
		if (name == "editInstrument")
		{
			if (m_onEditInstrument)
				m_onEditInstrument(row.channel);
			return;
		}
		if (name == "arrangerEditor")
		{
			if (m_onArrangerEditor)
				m_onArrangerEditor();
			return;
		}
		if (name == "editInPlace")
		{
			// Checked once the editor opens (showInPlace): a view of the engine's, which no project read follows.
			m_binding.send("editor.inPlace", {{"tracks", {row.id}}});
			return;
		}
		if (name == "showLanes")
		{
			m_display.showLanes(row.id, !m_display.lanesShown(row.id)); // checked with the lanes (showLaneRows)
			return;
		}
		if (name == "timeFormat" || name == "timeOffset" || name == "chordAudition" || name == "arrangerChain" ||
			name == "arrangerItem" || name == "arrangerRepeat")
			return; // they change with what is chosen or typed, or only show
		// The switches. Each goes from what its button shows, which is what the user saw and the engine's state unless
		// an earlier click's command is still out, and shows what it sends at once (#1852).
		const bool on = button.IsClassSet("checked");
		if (name == "activateMarkerTrack")
		{
			m_binding.send("marker.activateTrack", {{"track", row.id}}, showClick(button, row.id, name, true));
			return;
		}
		const Json& project = m_display.project();
		if (name == "read")
		{
			// Every automation lane of the track reads, or none does.
			Json commands = Json::array();
			for (const Json& lane : project.at("automation"))
				if (lane.at("track") == row.id)
					commands.push_back(
						{{"command", "automationLane.set"}, {"parameters", {{"lane", lane.at("id")}, {"read", !on}}}});
			if (!commands.empty())
				transaction(
					m_strings.text("undo.readAutomation"), std::move(commands), showClick(button, row.id, name, !on));
			return;
		}
		if (name == "write")
		{
			// While it writes, a click is the punch out, and the track stays write-enabled (reference manual pp.
			// 872, 885). Otherwise W switches the track's write enable, which turns reading on for its lanes when
			// enabling it (p. 871).
			if (button.IsClassSet("writing"))
			{
				m_binding.send("automation.punchOut", {{row.type == "bus" ? "bus" : "track", row.id}});
				return;
			}
			if (row.type == "bus")
			{
				m_binding.send(
					"bus.set", {{"bus", row.id}, {"writeAutomation", !on}}, showClick(button, row.id, name, !on));
				return;
			}
			m_binding.send(
				"track.set", {{"track", row.id}, {"writeAutomation", !on}}, showClick(button, row.id, name, !on));
			return;
		}
		if (name == "trim")
		{
			// The track's own trim mode (reference manual p. 888); only tracks with a channel show it.
			m_binding.send(
				"track.set", {{"track", row.id}, {"trimAutomation", !on}}, showClick(button, row.id, name, !on));
			return;
		}
		if (name == "tempoTrack")
		{
			m_binding.send("project.set", {{"tempoTrackActive", !on}}, showClick(button, row.id, name, !on));
			return;
		}
		if (transposeControl(name))
		{
			m_binding.send("transpose.setTrack", {{transposeKey(name), !on}}, showClick(button, row.id, name, !on));
			return;
		}
		if (chordControl(name))
		{
			m_binding.send("chord.setTrack", {{chordKey(name), !on}}, showClick(button, row.id, name, !on));
			return;
		}
		if (name == "arrangerMode")
		{
			m_binding.send("arranger.setMode", {{"mode", !on}}, showClick(button, row.id, name, !on));
			return;
		}
		if (name == "timeOffsetOn" || name == "groupEditing" || name == "lock" || name == "signatureLock" ||
			name == "tempoLock" || name == "showThumbnails" || name == "showFrameNumbers")
		{
			const std::string key = name == "signatureLock" || name == "tempoLock" ? "lock" : name;
			m_binding.send("track.set", {{"track", row.id}, {key, !on}}, showClick(button, row.id, name, !on));
			return;
		}
		if (name == "timeBase")
		{
			// Checked when linear.
			m_binding.send("track.set", {{"track", row.id}, {"timeBase", on ? "musical" : "linear"}},
				showClick(button, row.id, name, !on));
			return;
		}
		if (channelOf(row) == nullptr)
		{
			if ((row.type == "folder" && (name == "mute" || name == "solo")) || (row.type == "video" && name == "mute"))
				m_binding.send("track.set", {{"track", row.id}, {name, !on}}, showClick(button, row.id, name, !on));
			return;
		}
		if (name == "solo")
		{
			const bool defeated = button.IsClassSet("defeated");
			Json parameters = soloClick({{"solo", on}, {"soloDefeat", defeated}}, exclusive, defeat);
			const bool solo = parameters.value("solo", on);
			const bool soloDefeat = parameters.value("soloDefeat", defeated);
			parameters["channel"] = row.channel;
			m_binding.send("channel.set", std::move(parameters), showClick(button, row.id, name, solo, soloDefeat));
			return;
		}
		const std::string key = name == "record" ? "recordEnable" : name;
		m_binding.send("channel.set", {{"channel", row.channel}, {key, !on}}, showClick(button, row.id, name, !on));
	}

	std::function<void(const engine::Result&)> TrackList::showClick(
		Rml::Element& button, uint64_t track, const std::string& name, bool checked, bool defeated)
	{
		setClass(button, "checked", checked);
		if (name == "solo")
			setClass(button, "defeated", defeated);
		return switchSent(track, name, checked, defeated);
	}

	bool TrackList::switchedOn(const Row& row, const Json& track, const std::string& name) const
	{
		const Json& project = m_display.project();
		if (transposeControl(name))
			return project.at("transpose").value(transposeKey(name), false);
		if (chordControl(name))
			return project.at("chords").value(chordKey(name), false);
		if (name == "write")
			return track.value("writeAutomation", false);
		const Json* channel = channelOf(row);
		if (channel == nullptr) // a folder without a group channel (#2726)
			return (name == "mute" || name == "solo") && track.value(name, false);
		if (name == "record")
			return channel->at("recordEnable").get<bool>();
		return m_binding.playing(*channel, name).value(name, false);
	}

	void TrackList::toggleSelected(const std::string& name, const std::string& description)
	{
		const Json& project = m_display.project();
		if (!alive() || !project.is_object())
			return;
		struct Switch
		{
			const Row* row = nullptr;
			std::string control;
			bool on = false;
			bool defeated = false;
		};
		std::vector<Switch> switches;
		for (const uint64_t id : selection())
		{
			const size_t index = m_index.at(id);
			const Row& row = m_tracks[index];
			// The chord and transpose tracks have switches of their own.
			std::string control = name;
			if (row.type == "chord" && (name == "mute" || name == "record"))
				control = name == "mute" ? "chordMute" : "chordRecord";
			else if (row.type == "transpose" && name == "mute")
				control = "transposeMute";
			if (!applies(control, row.type, row.channel != 0) || (name == "write" && row.channel == 0) ||
				((name == "record" || name == "monitor") && lockedByFreeze(project, id)))
				continue;
			const Json* channel = channelOf(row);
			Switch found{&row, control, switchedOn(row, project.at("tracks").at(index), control),
				channel != nullptr && channel->value("soloDefeat", false)};
			if (const PendingClick* pending = pendingClick(id, control)) // pressed again before the project came
			{
				found.on = pending->checked;
				found.defeated = pending->defeated;
			}
			switches.push_back(std::move(found));
		}
		const bool on = std::any_of(switches.begin(), switches.end(), [](const Switch& each) { return !each.on; });
		Json commands = Json::array();
		std::vector<std::function<void(const engine::Result&)>> answered;
		for (const Switch& each : switches)
		{
			if (each.on == on)
				continue;
			const std::string key = name == "record" ? "recordEnable" : name;
			std::string command = "channel.set";
			Json parameters = {{"channel", each.row->channel}, {key, on}};
			if (chordControl(each.control))
			{
				command = "chord.setTrack";
				parameters = {{chordKey(each.control), on}};
			}
			else if (transposeControl(each.control))
			{
				command = "transpose.setTrack";
				parameters = {{transposeKey(each.control), on}};
			}
			else if (name == "write" || each.row->channel == 0)
			{
				command = "track.set";
				parameters = {{"track", each.row->id}, {name == "write" ? "writeAutomation" : key, on}};
			}
			commands.push_back({{"command", command}, {"parameters", std::move(parameters)}});
			answered.push_back(switchSent(each.row->id, each.control, on, each.defeated));
		}
		transaction(description, std::move(commands),
			[answered = std::move(answered)](const engine::Result& result)
			{
				for (const auto& each : answered)
					each(result);
			});
		showState(); // the buttons as sent
	}

	std::function<void(const engine::Result&)> TrackList::switchSent(
		uint64_t track, const std::string& name, bool checked, bool defeated)
	{
		PendingClick& pending = m_pendingClicks[{track, name}];
		++pending.out;
		pending.checked = checked;
		pending.defeated = defeated;
		return [this, alive = std::weak_ptr<bool>(m_alive), key = std::make_pair(track, name)](
				   const engine::Result& result)
		{
			if (alive.expired())
				return;
			const auto found = m_pendingClicks.find(key); // gone if another project came meanwhile
			if (found != m_pendingClicks.end())
			{
				// The engine answers in the order the commands came, so a project read handed on after this answer
				// has what the engine made of the click (pendingClick()).
				--found->second.out;
				found->second.answered = m_binding.handed();
			}
			if (result.ok())
				return;
			logging::warning("The track list's {} on {} failed: {}", key.second, key.first, result.error);
			// A refused command changed nothing, so no read follows it: the engine's state again, or what a later click
			// of the same switch sent.
			if (found != m_pendingClicks.end() && found->second.out <= 0)
				m_pendingClicks.erase(found);
			showState();
			place(); // the automation lanes' Read
		};
	}

	const TrackList::PendingClick* TrackList::pendingClick(uint64_t track, const std::string& name) const
	{
		const auto found = m_pendingClicks.find({track, name});
		if (found == m_pendingClicks.end())
			return nullptr;
		// Activate Arranger Mode's arranger.setMode brings no project read, but an arranger.changed after its answer.
		const uint64_t answered = found->second.answered;
		if (found->second.out <= 0 &&
			(m_display.read() > answered || (name == "arrangerMode" && m_arrangerHanded > answered)))
			return nullptr;
		return &found->second;
	}

	void TrackList::markerChange(Rml::Element& control, const std::string& value)
	{
		const Row* row = rowOf(&control);
		const auto name = control.GetAttribute<Rml::String>("control", "");
		const auto marker = static_cast<uint64_t>(std::strtoull(value.c_str(), nullptr, 10));
		if (row == nullptr || row->type != "marker" || !markerMenu(name) || marker == 0)
			return;
		if (auto* list = dynamic_cast<Rml::ElementFormControl*>(&control))
			list->SetValue(""); // the list's name again, so that the same marker can be chosen again
		if (name == "markerLocate")
		{
			m_binding.send("marker.locate", {{"marker", marker}});
			if (m_onMarker)
				m_onMarker(marker, false);
		}
		else if (name == "markerCycle")
		{
			m_binding.send("marker.setLocators", {{"marker", marker}});
		}
		else
		{
			for (const MarkerItem& item : readMarkers(m_display.project(), m_userFrames.framesPerSecond()).markers)
				if (item.id == marker)
					m_display.zoomTo(item.start, item.end);
		}
	}

	void TrackList::signatureOption(Rml::Element& control, const std::string& value)
	{
		if (control.GetAttribute<Rml::String>("control", "") != "signatureOptions" || value.empty())
			return;
		m_signatureOptionPressed = false;
		if (auto* list = dynamic_cast<Rml::ElementFormControl*>(&control))
			list->SetValue(""); // so that the same option can be chosen again, as in the marker tracks' lists
		if (value == "processBars")
			m_display.actions().at("tempo.openProcessBars")();
		else if (m_onClickPatternOption)
			m_onClickPatternOption(value);
	}

	void TrackList::readOutputPorts(const Json& ports)
	{
		m_outputPorts.clear();
		for (const Json& port : ports.at("ports"))
			if (!port.value("input", false) && port.value("present", true) && port.value("visible", true))
			{
				const std::string backend = port.at("backend").get<std::string>();
				const std::string id = port.at("id").get<std::string>();
				m_outputPorts.emplace_back(backend + "/out/" += id, port.value("showAs", id));
			}
		showState();
	}

	Json TrackList::outputChannel(const Json& channel) const
	{
		const Json* shown = m_binding.shown(m_outputStep, m_display.read());
		if (shown != nullptr)
			if (const auto change = shown->at(0).find(channel.at("id").dump()); change != shown->at(0).end())
			{
				Json current = channel;
				current.update(*change);
				return current;
			}
		return nullptr;
	}

	void TrackList::outputChange(Rml::Element& control, const std::string& value)
	{
		const Row* row = rowOf(&control);
		if (m_showingOutput || row == nullptr || row->type != "midi" ||
			control.GetAttribute<Rml::String>("control", "") != "output" || value.empty())
			return;
		Json parameters = {{"output", 0}, {"midiPort", ""}};
		if (value.rfind("device:", 0) == 0)
		{
			parameters["device"] = value.substr(7);
		}
		else if (value.find("/out/") != std::string::npos)
		{
			parameters["midiPort"] = value;
		}
		else
		{
			parameters["output"] = std::strtoull(value.c_str(), nullptr, 10);
			if (parameters.at("output") == 0)
				parameters["device"] = "";
		}
		std::vector<uint64_t> selected = selection();
		// As in the mixer, modifiers apply to the selection only when the row whose list was used is selected.
		if (!m_shiftAlt || std::find(selected.begin(), selected.end(), row->id) == selected.end())
			selected = {row->id};
		const Json* previous = m_binding.shown(m_outputStep, m_display.read());
		Json shown = previous != nullptr ? previous->at(0) : Json::object();
		Json commands = Json::array();
		for (const Row& each : m_tracks)
			if (each.type == "midi" && std::find(selected.begin(), selected.end(), each.id) != selected.end())
				if (const Json* channel = channelOf(each))
				{
					Json current = outputChannel(*channel);
					if (current.is_null())
						current = *channel;
					const bool same = std::all_of(parameters.items().begin(), parameters.items().end(),
						[&](const auto& field) { return current.value(field.key(), Json()) == field.value(); });
					if (same)
						continue;
					Json change = parameters;
					change["channel"] = each.channel;
					commands.push_back({{"command", "channel.set"}, {"parameters", std::move(change)}});
					shown[std::to_string(each.channel)].update(parameters);
				}
		if (commands.empty())
		{
			showState(); // Keep the list at the actual route when every target already has it.
			return;
		}
		m_binding.sendStep(
			0, m_outputStep, m_strings.text("undo.changeMidiOutput"), std::move(commands),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result&)
			{
				if (!alive.expired())
					showState();
			},
			Json::array({shown}));
		showState();
	}

	void TrackList::sliderChange(Rml::Element& control, const Rml::Event& event)
	{
		const auto name = control.GetAttribute<Rml::String>("control", "");
		if (name != "volume" && name != "pan")
			return;
		const Row* row = rowOf(&control);
		if (row == nullptr || row->channel == 0)
			return;
		const Json* channel = channelOf(*row);
		if (channel == nullptr)
			return;
		const bool midi = row->type == "midi";
		std::string param;
		if (midi)
			param = name == "volume" ? "midiVolume" : "midiPan";
		else
			param = name == "volume" ? "volume" : "pan";
		const double raw = event.GetParameter<float>("value", 0.0F);
		const Json value = midi ? Json(std::lround(raw)) : Json(raw);
		Json parameters = {{"channel", row->channel}, {param, value}};
		const std::string what = stepKey(m_stepOwner, row->channel, param);
		m_binding.sendStep(event.GetParameter<int>("gesture", 0), what,
			m_strings.text(name == "volume" ? "undo.changeVolume" : "undo.changePan"),
			Json::array({Json{{"command", "channel.set"}, {"parameters", std::move(parameters)}}}),
			[this, alive = std::weak_ptr<bool>(m_alive), what, param](const engine::Result& result)
			{
				if (alive.expired())
					return;
				if (!result.ok())
					logging::warning("Changing a track's {} failed: {}", param, result.error);
				if (!result.ok() || !m_binding.sending(what))
					showState();
			});
	}

	void TrackList::midiChannelChange(Rml::Element& control, const std::string& value)
	{
		const Row* row = rowOf(&control);
		if (row == nullptr || control.GetAttribute<Rml::String>("control", "") != "midiChannel" || value.empty())
			return;
		const Json* channel = channelOf(*row);
		const Json midiChannel = value == "any" ? Json(nullptr) : Json(std::stoi(value));
		if (channel != nullptr && channel->value("midiChannel", Json()) != midiChannel)
			m_binding.send("channel.set", {{"channel", row->channel}, {"midiChannel", midiChannel}});
	}

	void TrackList::programChange(Rml::Element& control, const std::string& value)
	{
		const Row* row = rowOf(&control);
		if (row == nullptr || control.GetAttribute<Rml::String>("control", "") != "program" || value.empty())
			return;
		const Json* channel = channelOf(*row);
		if (channel == nullptr)
			return;
		if (row->type == "instrument" && !InstrumentChoices::external(*channel))
		{
			const std::string current = m_instruments.programs(*channel).second;
			if (value == "none" && current != "none")
			{
				// No Program loads nothing, so the list shows the program the instrument still has. SetSelection, as
				// SetValue from inside the list's own change leaves its old option selected.
				if (auto* list = dynamic_cast<Rml::ElementFormControlSelect*>(&control))
					for (int i = 0; i < list->GetNumOptions(); ++i)
						if (list->GetOption(i)->GetAttribute<Rml::String>("value", "") == current)
							list->SetSelection(i);
			}
			else if (value != current)
			{
				m_binding.send("instrument.loadProgram", {{"channel", row->channel}, {"program", value}});
			}
			return;
		}
		Json patch = midipatches::choose(*channel, value);
		if (patch.is_null())
			return;
		patch["channel"] = row->channel;
		m_binding.send("channel.set", patch);
	}

	void TrackList::instrumentChange(Rml::Element& control, const std::string& value)
	{
		const Row* row = rowOf(&control);
		if (row == nullptr || control.GetAttribute<Rml::String>("control", "") != "instrument")
			return;
		if (const Json* channel = channelOf(*row);
			channel != nullptr && channel->value("instrument", std::string()) != value)
			m_binding.send("channel.set", {{"channel", row->channel}, {"instrument", value}},
				[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (alive.expired() || result.ok())
						return;
					logging::warning("Changing a track's instrument failed: {}", result.error);
					showState(); // the instrument it still has
				});
	}

	void TrackList::rulerChange(Rml::Element& control, const std::string& value)
	{
		const Row* row = rowOf(&control);
		const auto name = control.GetAttribute<Rml::String>("control", "");
		if (row == nullptr || row->type != "ruler")
			return;
		const Json& project = m_display.project();
		const Json& track = project.at("tracks").at(m_index.at(row->id));
		if (name == "timeFormat")
		{
			if (!value.empty() && track.value("timeFormat", std::string()) != value)
				m_binding.send("track.set", {{"track", row->id}, {"timeFormat", value}});
			return;
		}
		if (name != "timeOffset")
			return;
		// A position typed in the track's time format; the display shows the offset again for anything else, and for
		// the offset it has, which no undo step changes to itself (#814).
		TimeContext time = m_display.time();
		time.userFramesPerSecond = m_userFrames.framesPerSecond();
		const std::optional<TimeFormat> format = timeFormatFromName(track.value("timeFormat", std::string()));
		const std::optional<double> seconds = format ? parseTime(*format, value, time) : std::nullopt;
		if (seconds && inTimeBase(track, *seconds, time) != track.value("timeOffset", int64_t{0}))
			m_binding.send("track.set", {{"track", row->id}, {"timeOffset", inTimeBase(track, *seconds, time)}});
		else
			control.SetAttribute("value", format ? formatTime(*format, offsetSeconds(track, time), time) : "");
	}

	void TrackList::transaction(
		const std::string& description, Json commands, std::function<void(const engine::Result&)> done)
	{
		if (commands.empty())
			return;
		m_binding.send(
			"history.transaction", {{"description", description}, {"commands", std::move(commands)}}, std::move(done));
	}

	void TrackList::removeSelected()
	{
		const std::vector<uint64_t> tracks = topSelection();
		if (tracks.empty())
			return;
		// Whether they hold anything, or tracks inside them do (a folder takes the tracks inside it along).
		const std::set<uint64_t> removed(tracks.begin(), tracks.end());
		const auto goes = [this, &removed](const Row& row)
		{
			for (uint64_t track = row.id; track != 0; track = m_tracks[m_index.at(track)].parent)
				if (removed.count(track) != 0)
					return true;
			return false;
		};
		const bool holds =
			std::any_of(m_tracks.begin(), m_tracks.end(), [&goes](const Row& row) { return row.holds && goes(row); });
		if (!holds || !m_warnBeforeRemoving)
		{
			removeTracks(tracks);
			return;
		}
		if (m_removeDialog)
			return; // asking already
		// From the folder of the list's document, modal (reference manual p. 213).
		const std::string path = std::filesystem::u8path(m_root->GetOwnerDocument()->GetSourceURL())
									 .replace_filename("remove-tracks.rml")
									 .generic_u8string();
		Rml::ElementDocument* dialog = m_root->GetContext()->LoadDocument(path);
		if (dialog == nullptr)
		{
			logging::warning("The track list can't open the dialog {}", path);
			return;
		}
		m_removing = tracks;
		m_removeDialog = dialog->GetObserverPtr();
		dialog->AddEventListener(g_dialogCloseEvent, this);
		dialog->Show(Rml::ModalFlag::Modal);
	}

	void TrackList::closedRemoveDialog(Rml::Event& event)
	{
		if (event.GetType() != g_dialogCloseEvent)
			return;
		Rml::Element* dialog = m_removeDialog.get();
		dialog->RemoveEventListener(g_dialogCloseEvent, this);
		m_removeDialog.reset();
		const std::vector<uint64_t> tracks = std::exchange(m_removing, {});
		if (event.GetParameter<Rml::String>("result", "") != "ok" || !alive())
			return;
		if (const Rml::Element* off = dialog->GetElementById("remove-tracks-dont-warn");
			off != nullptr && off->HasAttribute("checked"))
		{
			m_warnBeforeRemoving = false;
			m_binding.send("settings.set", {{"key", "ui.removeTracksWarning"}, {"value", false}});
		}
		// Those that are still there.
		std::vector<uint64_t> still;
		std::copy_if(tracks.begin(), tracks.end(), std::back_inserter(still),
			[this](uint64_t track) { return m_index.count(track) != 0; });
		removeTracks(still);
	}

	void TrackList::openChordDialog(const char* file, std::vector<uint64_t> parts)
	{
		if (m_chordDialog)
			return;
		const std::string path = std::filesystem::u8path(m_root->GetOwnerDocument()->GetSourceURL())
									 .replace_filename(file)
									 .generic_u8string();
		Rml::ElementDocument* dialog = m_root->GetContext()->LoadDocument(path);
		if (dialog == nullptr)
		{
			logging::warning("The track list can't open the dialog {}", path);
			return;
		}
		m_chordParts = std::move(parts);
		m_chordDialog = dialog->GetObserverPtr();
		dialog->AddEventListener(g_dialogCloseEvent, this);
		dialog->Show(Rml::ModalFlag::Modal);
	}

	void TrackList::closedChordDialog(Rml::Event& event)
	{
		if (event.GetType() != g_dialogCloseEvent)
			return;
		Rml::Element* dialog = m_chordDialog.get();
		dialog->RemoveEventListener(g_dialogCloseEvent, this);
		m_chordDialog.reset();
		const std::vector<uint64_t> parts = std::exchange(m_chordParts, {});
		if (event.GetParameter<Rml::String>("result", "") != "ok" || !alive())
			return;
		const auto checked = [dialog](const char* id)
		{
			const Rml::Element* box = dialog->GetElementById(id);
			return box != nullptr && box->HasAttribute("checked");
		};
		if (const Rml::Element* length = dialog->GetElementById("chord-events-min-length"))
		{
			// Ticks of 480 to a quarter note, as the dialog shows them.
			const auto shown = static_cast<int64_t>(std::lround(length->GetAttribute<float>("value", 0.0F)));
			m_binding.send("chord.fromMidi",
				{{"parts", parts}, {"includeBass", checked("chord-events-bass")},
					{"includeTensions", checked("chord-events-tensions")},
					{"detectArpeggios", checked("chord-events-arpeggios")},
					{"sustainPedal", checked("chord-events-sustain")},
					{"minLength", shown * (time::g_ticksPerQuarter / 480)}});
		}
		else if (const auto* mode = dynamic_cast<Rml::ElementFormControl*>(dialog->GetElementById("map-chord-mode")))
		{
			m_binding.send("chord.map", {{"parts", parts}, {"mode", mode->GetValue()}});
		}
	}

	void TrackList::readSetting(const char* key, std::function<void(const Json&)> then)
	{
		m_binding.send("settings.get", {{"key", key}},
			[then = std::move(then), alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					then(result.value.at("value"));
			});
	}

	void TrackList::withFreezeOptions(std::function<void(const Json&)> then)
	{
		readSetting("render.freezeTail",
			[this, then = std::move(then)](const Json& tail)
			{
				readSetting("render.freezeInserts",
					[tail, then](const Json& inserts) { then({{"tail", tail}, {"includeInserts", inserts}}); });
			});
	}

	void TrackList::unfreezeTracks(std::vector<uint64_t> tracks, bool ask, Rml::ObserverPtr<Rml::Element> from)
	{
		// track.unfreeze's deleteFiles from the user setting (Unfreeze Channel Options, p. 993).
		readSetting("render.deleteFreezeFiles",
			[this, tracks = std::move(tracks), ask, from = std::move(from)](const Json& deleteFiles)
			{
				const Json target = {{"tracks", tracks}};
				if (ask)
				{
					openRenderDialog("unfreeze-options.rml", target, {{"deleteFiles", deleteFiles}}, from);
				}
				else
				{
					m_binding.send("track.unfreeze", {{"tracks", tracks}, {"deleteFiles", deleteFiles}});
				}
			});
	}

	void TrackList::freezeTracks(const std::vector<uint64_t>& tracks, bool ask, Rml::ObserverPtr<Rml::Element> from)
	{
		// The tracks that aren't frozen, or if every one is, the frozen ones (to unfreeze).
		const Json& project = m_display.project();
		std::vector<uint64_t> unfrozen;
		std::vector<uint64_t> frozen;
		for (const uint64_t track : tracks)
		{
			const auto found = m_index.find(track);
			if (found == m_index.end() || !project.is_object())
				continue;
			(project.at("tracks").at(found->second).at("frozen").is_null() ? unfrozen : frozen).push_back(track);
		}
		if (!unfrozen.empty())
			withFreezeOptions(
				[this, ask, tracks = std::move(unfrozen), from = std::move(from)](const Json& options)
				{
					if (ask)
					{
						openRenderDialog("freeze-options.rml", {{"tracks", tracks}}, options, from);
					}
					else
					{
						Json parameters = options;
						parameters["tracks"] = tracks;
						m_binding.send("track.freeze", parameters);
					}
				});
		else if (!frozen.empty())
			unfreezeTracks(std::move(frozen), ask, std::move(from));
	}

	void TrackList::freezeChannelSettings(Rml::Element* from, uint64_t track)
	{
		// Freeze Channel in the inspector and the mixer (reference manual pp. 220, 991-993) freezes the one track,
		// whatever else is selected (p. 220); the rack also uses it for standalone returns. The dialogs open in the
		// window of from, a mixer strip's element, or this list's own window for the inspector's button.
		const auto found = m_index.find(track);
		if (found == m_index.end())
			return;
		if (const std::string& type = m_tracks[found->second].type;
			type == "audio" || type == "instrument" || type == "rackInstrument")
			freezeTracks({track}, true, from != nullptr ? from->GetObserverPtr() : Rml::ObserverPtr<Rml::Element>());
	}

	void TrackList::openRenderDialog(
		const char* file, Json target, const Json& options, const Rml::ObserverPtr<Rml::Element>& from)
	{
		if (m_renderDialog || !alive())
			return;
		// The dialog opens in the window of the element that asked for it, such as a mixer strip's, or this list's
		// own window; an element that went, its window closed, falls back to this list's.
		Rml::Context* into = from ? from->GetContext() : nullptr;
		if (into == nullptr && m_root)
			into = m_root->GetContext();
		if (into == nullptr)
			return;
		const std::string path = std::filesystem::u8path(m_root->GetOwnerDocument()->GetSourceURL())
									 .replace_filename(file)
									 .generic_u8string();
		Rml::ElementDocument* dialog = into->LoadDocument(path);
		if (dialog == nullptr)
		{
			logging::warning("The track list can't open the dialog {}", path);
			return;
		}
		if (Rml::Element* tail = dialog->GetElementById("freeze-tail"); tail != nullptr && options.contains("tail"))
			tail->SetAttribute("value", options.at("tail").get<double>());
		if (Rml::Element* inserts = dialog->GetElementById("freeze-inserts");
			inserts != nullptr && !options.value("includeInserts", true))
			inserts->RemoveAttribute("checked");
		if (Rml::Element* remove = dialog->GetElementById("unfreeze-delete");
			remove != nullptr && options.value("deleteFiles", false))
		{
			remove->SetAttribute("checked", "");
			if (Rml::Element* keep = dialog->GetElementById("unfreeze-keep"))
				keep->RemoveAttribute("checked");
		}
		if (dialog->GetElementById("render-settings-dialog") != nullptr)
		{
			// A selection renders without changing its tracks: Render Selection has no Source Tracks and Hide Source
			// Tracks, and Source Events, which mutes the selection's events and parts (pp. 1473, 1476), only there.
			const bool selection = target.contains("events") || target.contains("start");
			if (Rml::Element* title = dialog->GetElementById("render-settings-title"); title != nullptr && selection)
				title->SetInnerRML(Rml::StringUtilities::EncodeRml(m_strings.text("render.selectionTitle")));
			for (const auto& [row, removed] : {std::pair{"render-source-row", selection},
					 std::pair{"render-hide-row", selection}, std::pair{"render-source-events-row", !selection}})
				if (Rml::Element* found = dialog->GetElementById(row); found != nullptr && removed)
					found->GetParentNode()->RemoveChild(found);
			if (Rml::Element* hide = dialog->GetElementById("render-hide");
				hide != nullptr && options.value("hideSourceTracks", false))
				hide->SetAttribute("checked", "");
			for (const auto& [id, key] : g_renderSelects)
				if (auto* select = dynamic_cast<Rml::ElementFormControlSelect*>(dialog->GetElementById(id));
					select != nullptr && options.contains(key))
					select->SetValue(options.at(key).get<std::string>());
			// Tail Mode: tailBars in bars and beats, tail in seconds, neither off.
			const char* tailMode = "off";
			if (options.contains("tailBars"))
				tailMode = "bars";
			else if (options.contains("tail"))
				tailMode = "seconds";
			if (auto* mode = dynamic_cast<Rml::ElementFormControlSelect*>(dialog->GetElementById("render-tail-mode")))
				mode->SetValue(tailMode);
			if (Rml::Element* tail = dialog->GetElementById("render-tail"))
				tail->SetAttribute("value", options.value("tailBars", options.value("tail", 0.0)));
			if (auto* folder = dynamic_cast<Rml::ElementFormControlInput*>(dialog->GetElementById("render-folder")))
				folder->SetValue(options.value("folder", std::string()));
			if (Rml::Element* row = dialog->GetElementById("render-mixdown-row");
				row != nullptr && target.at("tracks").size() < 2)
				row->GetParentNode()->RemoveChild(row);
			else if (Rml::Element* mixdown = dialog->GetElementById("render-mixdown");
				mixdown != nullptr && options.value("mixdown", false))
				mixdown->SetAttribute("checked", "");
			if (options.contains("name"))
			{
				if (Rml::Element* custom = dialog->GetElementById("render-custom-name"))
					custom->SetAttribute("checked", "");
				if (auto* name = dynamic_cast<Rml::ElementFormControlInput*>(dialog->GetElementById("render-name")))
					name->SetValue(options.at("name").get<std::string>());
			}
		}
		m_renderTarget = std::move(target);
		m_renderOptions = options;
		m_renderDialog = dialog->GetObserverPtr();
		limitRenderOptions(*dialog);
		dialog->AddEventListener(g_dialogCloseEvent, this);
		for (const Rml::EventId id : g_renderDialogEvents)
			dialog->AddEventListener(id, this);
		dialog->Show(Rml::ModalFlag::Modal);
	}

	void TrackList::closedRenderDialog(Rml::Event& event)
	{
		// File Path's button chooses the folder in a file dialog.
		if (event.GetId() == Rml::EventId::Click && event.GetTargetElement()->GetId() == "render-folder-choose" &&
			m_chooseFolder)
		{
			Rml::Element* field = m_renderDialog->GetElementById("render-folder");
			m_chooseFolder(m_strings.text("fileDialog.filePath"),
				[field = field != nullptr ? field->GetObserverPtr() : Rml::ObserverPtr<Rml::Element>()](
					const std::string& folder)
				{
					if (auto* input = dynamic_cast<Rml::ElementFormControlInput*>(field.get()))
						input->SetValue(folder);
				});
			return;
		}
		if (event.GetId() == Rml::EventId::Change)
		{
			limitRenderOptions(*m_renderDialog.get());
			return;
		}
		if (event.GetType() != g_dialogCloseEvent)
			return;
		Rml::Element* dialog = m_renderDialog.get();
		dialog->RemoveEventListener(g_dialogCloseEvent, this);
		for (const Rml::EventId id : g_renderDialogEvents)
			dialog->RemoveEventListener(id, this);
		m_renderDialog.reset();
		Json parameters = std::exchange(m_renderTarget, Json());
		Json options = std::exchange(m_renderOptions, Json());
		if (event.GetParameter<Rml::String>("result", "") != "ok" || !alive())
			return;
		if (const Rml::Element* tail = dialog->GetElementById("freeze-tail"))
		{
			const auto seconds = tail->GetAttribute<double>("value", 30.0);
			const Rml::Element* inserts = dialog->GetElementById("freeze-inserts");
			const bool included = inserts == nullptr || inserts->HasAttribute("checked");
			m_binding.send("settings.set", {{"key", "render.freezeTail"}, {"value", seconds}});
			m_binding.send("settings.set", {{"key", "render.freezeInserts"}, {"value", included}});
			parameters["tail"] = seconds;
			parameters["includeInserts"] = included;
			m_binding.send("track.freeze", parameters);
			return;
		}
		if (const Rml::Element* remove = dialog->GetElementById("unfreeze-delete"))
		{
			parameters["deleteFiles"] = remove->HasAttribute("checked");
			m_binding.send("settings.set", {{"key", "render.deleteFreezeFiles"}, {"value", parameters["deleteFiles"]}});
			m_binding.send("track.unfreeze", parameters);
			return;
		}
		for (const auto& [id, key] : g_renderSelects)
			if (const auto* select = dynamic_cast<Rml::ElementFormControlSelect*>(dialog->GetElementById(id)))
				options[key] = select->GetValue();
		if (const Rml::Element* hide = dialog->GetElementById("render-hide"))
			options["hideSourceTracks"] = hide->HasAttribute("checked");
		options.erase("tail");
		options.erase("tailBars");
		const auto* tailMode = dynamic_cast<Rml::ElementFormControlSelect*>(dialog->GetElementById("render-tail-mode"));
		if (const Rml::Element* tail = dialog->GetElementById("render-tail"); tail != nullptr && tailMode != nullptr)
		{
			const auto size = tail->GetAttribute<double>("value", 0.0);
			if (tailMode->GetValue() == "seconds")
				options["tail"] = size;
			else if (tailMode->GetValue() == "bars")
				options["tailBars"] = size; // limitRenderOptions keeps it within track.renderInPlace's limit
		}
		options.erase("folder");
		if (const auto* folder = dynamic_cast<Rml::ElementFormControlInput*>(dialog->GetElementById("render-folder"));
			folder != nullptr && !folder->GetValue().empty())
			options["folder"] = folder->GetValue();
		if (const Rml::Element* mixdown = dialog->GetElementById("render-mixdown"))
			options["mixdown"] = mixdown->HasAttribute("checked");
		const Rml::Element* custom = dialog->GetElementById("render-custom-name");
		const auto* name = dynamic_cast<Rml::ElementFormControlInput*>(dialog->GetElementById("render-name"));
		options.erase("name");
		if (custom != nullptr && custom->HasAttribute("checked") && name != nullptr && !name->GetValue().empty())
			options["name"] = name->GetValue();
		m_binding.send("settings.set", {{"key", "render.options"}, {"value", options}});
		m_binding.send("track.renderInPlace", renderParameters(parameters, options));
	}

	void TrackList::removeTracks(const std::vector<uint64_t>& tracks)
	{
		if (tracks.empty())
			return;
		Json commands = Json::array();
		for (const uint64_t track : tracks)
			commands.push_back({{"command", "track.remove"}, {"parameters", {{"track", track}}}});
		transaction(m_strings.text("undo.removeSelectedTracks"), std::move(commands));
	}

	std::vector<uint64_t> TrackList::topSelection() const
	{
		const std::vector<uint64_t> tracks = selection();
		std::vector<uint64_t> top;
		for (const uint64_t track : tracks)
		{
			bool inside = false;
			for (uint64_t parent = m_tracks[m_index.at(track)].parent; parent != 0 && !inside;
				parent = m_tracks[m_index.at(parent)].parent)
				inside = std::find(tracks.begin(), tracks.end(), parent) != tracks.end();
			if (!inside)
				top.push_back(track);
		}
		return top;
	}

	void TrackList::step(int direction)
	{
		// The tracks shown, without their automation tracks' lanes.
		std::vector<uint64_t> lanes;
		for (size_t lane = 0; lane < m_display.laneTracks().size(); ++lane)
			if (ownLane(lane))
				lanes.push_back(m_display.laneTracks()[lane]);
		if (lanes.empty())
			return;
		const auto choose = [this](uint64_t track)
		{
			select({track});
			reveal(track);
			// The first event on it too, unless the user setting says Up and Down only select tracks (p. 218).
			if (!m_upDownTracksOnly && !m_display.selection().empty())
				m_display.selectFirstOn(track);
		};
		auto topmost = static_cast<std::ptrdiff_t>(lanes.size());
		auto bottommost = std::ptrdiff_t{-1};
		for (const uint64_t track : selectedRows())
		{
			const auto at = std::find(lanes.begin(), lanes.end(), track);
			if (at == lanes.end())
				continue;
			const auto index = at - lanes.begin();
			topmost = std::min(topmost, index);
			bottommost = std::max(bottommost, index);
		}
		if (topmost == static_cast<std::ptrdiff_t>(lanes.size()))
		{
			choose(lanes.front()); // nothing selected: start from the first track
			return;
		}
		// Up goes above the topmost selected track, Down below the bottommost; at the edges nothing changes, and no
		// event gets selected (#573).
		const std::ptrdiff_t index = (direction < 0 ? topmost : bottommost) + direction;
		if (index < 0 || index >= static_cast<std::ptrdiff_t>(lanes.size()))
			return;
		choose(lanes[static_cast<size_t>(index)]);
	}

	void TrackList::reveal(uint64_t track)
	{
		const std::vector<uint64_t>& lanes = m_display.laneTracks();
		const std::vector<double>& tops = m_display.laneTops();
		const auto at = std::find(lanes.begin(), lanes.end(), track);
		if (!alive() || at == lanes.end())
			return;
		const auto lane = static_cast<size_t>(at - lanes.begin());
		const double shown = m_rows->GetClientHeight() / dpRatio();
		const double top = m_display.view().top;
		// With its automation tracks below it, as far as they fit.
		size_t end = lane + 1;
		while (end < lanes.size() && lanes[end] == track)
			++end;
		if (tops[lane] < top)
			m_display.scrollVertically(tops[lane]);
		else if (tops[end] > top + shown)
			m_display.scrollVertically(std::min(tops[lane], tops[end] - shown));
		place();
	}

	void TrackList::rename(uint64_t track)
	{
		finishRename(true);
		Rml::Element* element = rowElement(track);
		Rml::Element* field = element == nullptr ? nullptr : element->QuerySelector(".track-name-field");
		if (field == nullptr)
			return;
		m_renaming = track;
		m_renamed = m_display.project().at("tracks").at(m_index.at(track)).at("name").get<std::string>();
		// The field shows instead of the name while the row has .renaming.
		element->SetClass("renaming", true);
		field->SetAttribute("value", m_renamed);
		field->Focus();
		if (auto* input = dynamic_cast<Rml::ElementFormControlInput*>(field))
			input->Select(); // typing replaces the name
		if (Rml::Context* context = field->GetContext())
			context->RequestNextUpdate(0);
	}

	void TrackList::finishRename(bool keep)
	{
		// Called from the field's own events: it hides the field rather than removing it.
		const uint64_t track = std::exchange(m_renaming, 0);
		Rml::Element* element = track == 0 ? nullptr : rowElement(track);
		Rml::Element* name = element == nullptr ? nullptr : element->QuerySelector(".track-name");
		const Rml::Element* field = element == nullptr ? nullptr : element->QuerySelector(".track-name-field");
		if (name == nullptr || field == nullptr)
			return;
		const auto typed = field->GetAttribute<Rml::String>("value", m_renamed);
		element->SetClass("renaming", false);
		name->SetInnerRML(Rml::StringUtilities::EncodeRml(keep ? typed : m_renamed));
		if (keep && typed != m_renamed)
			m_binding.send(m_display.isBus(track) ? "bus.set" : "track.set",
				{{m_display.isBus(track) ? "bus" : "track", track}, {"name", typed}});
		m_view->Focus(); // the keys go on selecting tracks
	}

	uint64_t TrackList::laneAt(Rml::Element* element) const
	{
		for (; element != nullptr && element != m_view; element = element->GetParentNode())
			if (element->IsClassSet("automation-row"))
				return static_cast<uint64_t>(element->GetAttribute<double>("lane", 0.0));
		return 0;
	}

	std::vector<uint64_t> TrackList::selectedLanes(bool unadded) const
	{
		std::vector<uint64_t> lanes;
		for (const uint64_t lane : m_selectedLanes)
			if (laneOf(lane) != nullptr && (unadded || m_display.unaddedLane(lane) == nullptr))
				lanes.push_back(lane);
		return lanes;
	}

	void TrackList::pasteSelectedParameters()
	{
		// An unadded automation track (#1918) is pasted onto as its track and target: automation.paste adds its lane
		// only if it pastes into it, in the paste's one undo step (#2018).
		Json lanes = Json::array();
		Json targets = Json::array();
		for (const uint64_t lane : selectedLanes(true))
			if (const Json* unadded = m_display.unaddedLane(lane))
				targets.push_back(
					{{m_display.isBus(unadded->at("track").get<uint64_t>()) ? "bus" : "track", unadded->at("track")},
						{"target", unadded->at("target")}});
			else
				lanes.push_back(lane);
		if (!lanes.empty() || !targets.empty())
			m_binding.send("automation.paste", {{"lanes", std::move(lanes)}, {"targets", std::move(targets)}});
	}

	void TrackList::selectLane(Rml::Event& event, uint64_t lane)
	{
		const int button = event.GetParameter<int>("button", 0);
		for (const Rml::Element* part = event.GetTargetElement(); lane != 0 && part != nullptr;
			part = part->GetParentNode())
			if (part->GetTagName() == "button")
				return; // the automation track's buttons
		if (lane == 0)
		{
			if (button == 0)
				m_selectedLanes.clear();
		}
		else if (button == 0 && (held(event, "ctrl_key") || held(event, "meta_key") || held(event, "shift_key")))
		{
			if (m_selectedLanes.erase(lane) == 0)
				m_selectedLanes.insert(lane);
		}
		else if (button == 0 || (button == 1 && m_selectedLanes.count(lane) == 0))
		{
			m_selectedLanes = {lane}; // a right click on one that isn't selected selects it, for the context menu
		}
		showLaneSelection();
	}

	void TrackList::deselectLanes()
	{
		m_selectedLanes.clear();
		if (alive())
			showLaneSelection();
	}

	void TrackList::showLaneSelection()
	{
		Rml::ElementList rows;
		m_view->QuerySelectorAll(rows, ".automation-row");
		for (Rml::Element* row : rows)
		{
			const std::optional<Lane> lane = headerAt(row);
			setClass(
				*row, "selected", lane ? m_selectedHeaders.count(*lane) != 0 : m_selectedLanes.count(laneAt(row)) != 0);
		}
	}

	std::optional<TrackList::Lane> TrackList::headerAt(Rml::Element* element) const
	{
		const Row* row = rowOf(element);
		for (; row != nullptr && element != nullptr && element != m_view; element = element->GetParentNode())
			if (element->IsClassSet("lane-row"))
				return Lane{row->id, element->GetAttribute<int>("take", 0)};
		return std::nullopt;
	}

	std::vector<int> TrackList::selectedLanesOf(uint64_t track) const
	{
		std::vector<int> lanes;
		for (size_t lane = 0; lane < m_display.laneTracks().size(); ++lane)
			if (const int take = m_display.laneTakes()[lane];
				take >= 0 && m_display.laneTracks()[lane] == track && m_selectedHeaders.count({track, take}) != 0)
				lanes.push_back(take);
		return lanes;
	}

	void TrackList::headerDown(Rml::Event& event, const Lane& lane)
	{
		const int button = event.GetParameter<int>("button", 0);
		for (const Rml::Element* part = event.GetTargetElement(); part != nullptr && !part->IsClassSet("lane-row");
			part = part->GetParentNode())
			if (part->GetTagName() == "button")
				return; // Solo
		const bool control = held(event, "ctrl_key") || held(event, "meta_key");
		const auto y = event.GetParameter<float>("mouse_y", 0.0F);
		const bool edge = button == 0 && heightEdge(event.GetTargetElement(), y) != nullptr;
		// Its track is selected with it, as the menus work on the selected tracks; with Ctrl or Shift beside others.
		std::vector<uint64_t> tracks = selectedRows();
		const bool selected = std::find(tracks.begin(), tracks.end(), lane.first) != tracks.end();
		const bool chosen = m_selectedHeaders.count(lane) != 0;
		if (!edge && button == 0 && (control || held(event, "shift_key")))
		{
			if (chosen)
				m_selectedHeaders.erase(lane);
			else
				m_selectedHeaders.insert(lane);
			if (!selected)
			{
				tracks.push_back(lane.first);
				select(tracks);
			}
		}
		else if (!edge && !chosen) // a press on one of several keeps them, to move them or for the context menu
		{
			m_selectedHeaders = {lane};
			if (!selected)
				select({lane.first});
		}
		showLaneSelection();
		if (button != 0)
			return;
		deselectLanes(); // the automation tracks
		m_drag = edge ? Drag::LaneHeight : Drag::LanePressed;
		m_dragY = y;
		m_dragTrack = lane.first;
		m_dragHeader = lane.second;
		m_dragHeight = m_display.laneHeight(lane.first, lane.second);
		m_dragAll = control;
		m_laneHeights = m_display.ownLaneHeights();
		m_sizedLanes.clear();
	}

	void TrackList::headerMove(double dy, float y)
	{
		const std::vector<uint64_t>& tracks = m_display.laneTracks();
		const std::vector<int>& takes = m_display.laneTakes();
		const std::vector<double>& tops = m_display.laneTops();
		if (m_drag == Drag::LaneHeight)
		{
			if (dy == 0.0 && m_sizedLanes.empty())
				return;
			// With Ctrl every lane of the track, as Ctrl on a track sizes every track.
			EventDisplay::LaneHeights heights = m_display.ownLaneHeights();
			for (size_t lane = 0; lane < tracks.size(); ++lane)
				if (tracks[lane] == m_dragTrack && (m_dragAll ? takes[lane] >= 0 : takes[lane] == m_dragHeader))
				{
					heights[{m_dragTrack, takes[lane]}] = m_dragHeight + (dy / m_display.view().trackZoom);
					m_sizedLanes.insert({m_dragTrack, takes[lane]});
				}
			m_display.setOwnLaneHeights(std::move(heights));
			return;
		}
		if (m_drag == Drag::LanePressed && std::abs(dy) < g_dragThreshold)
			return;
		m_drag = Drag::LaneMove;
		// Before the first lane of the track whose middle is below the mouse, or below the last one.
		const double at = ((y - m_rows->GetAbsoluteTop()) / dpRatio()) + m_display.view().top;
		double top = 0.0;
		for (size_t lane = 0; lane < tracks.size(); ++lane)
			if (tracks[lane] == m_dragTrack && takes[lane] >= 0)
			{
				const bool before = at < (tops[lane] + tops[lane + 1]) / 2.0;
				m_dropLane = before ? takes[lane] : takes[lane] + 1;
				top = before ? tops[lane] : tops[lane + 1];
				if (before)
					break;
			}
		m_dropLine->SetProperty(Rml::PropertyId::Top, dp(top - m_display.view().top));
		setClass(*m_dropLine, "shown", true);
	}

	void TrackList::moveLanes()
	{
		std::vector<int> lanes = selectedLanesOf(m_dragTrack);
		if (std::find(lanes.begin(), lanes.end(), m_dragHeader) == lanes.end())
			lanes = {m_dragHeader};
		const int first = m_dropLane -
			static_cast<int>(std::count_if(lanes.begin(), lanes.end(), [this](int lane) { return lane < m_dropLane; }));
		m_binding.send("track.moveLanes", {{"track", m_dragTrack}, {"lanes", lanes}, {"before", m_dropLane}},
			[this, track = m_dragTrack, first, count = static_cast<int>(lanes.size()), refused = refusal(),
				alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				refused(result);
				if (alive.expired() || !result.ok())
					return;
				// The lanes stay selected where they are now.
				m_selectedHeaders.clear();
				for (int lane = first; lane < first + count; ++lane)
					m_selectedHeaders.insert({track, lane});
				showLaneSelection();
			});
	}

	void TrackList::endLaneHeightDrag()
	{
		// As endHeightDrag: only what the drag changed from what the engine has.
		Json heights = Json::array();
		for (const Lane& lane : m_sizedLanes)
		{
			const auto before = m_laneHeights.find(lane);
			const double height = m_display.laneHeight(lane.first, lane.second);
			if (m_index.count(lane.first) != 0 &&
				height != (before == m_laneHeights.end() ? m_display.ownHeight(lane.first) : before->second))
				heights.push_back({{"track", lane.first}, {"lane", lane.second}, {"height", height}});
		}
		m_sizedLanes.clear();
		if (!heights.empty())
			setLayout({{"laneHeights", std::move(heights)}});
	}

	void TrackList::createVersionsFromLanes()
	{
		const std::vector<uint64_t> tracks = versioned();
		if (tracks.empty())
			return;
		// The selected lanes of a track, or all of a track without any (reference manual p. 237).
		Json lanes = Json::array();
		for (const uint64_t track : tracks)
			for (const int lane : selectedLanesOf(track))
				lanes.push_back({{"track", track}, {"lane", lane}});
		m_binding.send("trackVersion.fromLanes", {{"tracks", tracks}, {"lanes", std::move(lanes)}}, refusal());
	}

	std::function<void(const engine::Result&)> TrackList::refusal()
	{
		return [this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
		{
			if (!alive.expired() && !result.ok())
				m_display.showRefusal(result.error);
		};
	}

	void TrackList::addTrack()
	{
		const std::vector<uint64_t> tracks = selection();
		Json parameters = {{"type", "midi"}};
		bool midiInputNone = false;
		if (const auto found = tracks.empty() ? m_index.end() : m_index.find(tracks.back()); found != m_index.end())
		{
			const Row& below = m_tracks[found->second];
			if (below.type == "audio" || below.type == "midi")
			{
				parameters["type"] = below.type;
				for (const Json& channel : m_display.project().at("channels"))
					if (channel.at("id") == below.channel)
					{
						if (below.type == "audio")
							parameters["input"] = channel.at("input");
						else
							midiInputNone = channel.at("midiInput") == "none"; // a new channel's input is all
						parameters["output"] = channel.at("output");
					}
			}
			// Below it, in its folder.
			const auto before =
				std::count_if(m_tracks.begin(), m_tracks.begin() + static_cast<std::ptrdiff_t>(found->second),
					[&below](const Row& row) { return row.parent == below.parent; });
			parameters["parent"] = below.parent;
			parameters["index"] = before + 1;
		}
		if (!midiInputNone)
		{
			m_binding.send("track.add", parameters,
				[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (alive.expired())
						return;
					if (result.ok())
						selectAdded({result.value.at("track").at("id").get<uint64_t>()});
					else
						logging::warning("The track list can't add a track: {}", result.error);
				});
			return;
		}
		// track.add doesn't take midiInput, so a channel.set for the new channel follows it (reference manual p. 198:
		// the same input bus); the transaction's merge key joins it into the track.add's undo step. The key is one of
		// its own per double click, so that two of them stay two steps.
		const std::string merge = "tracklist.addTrack " + std::to_string(++m_addTrackMerges);
		const Json add = {{"command", "track.add"}, {"parameters", std::move(parameters)}};
		m_binding.send("history.transaction",
			{{"description", m_strings.text("undo.addTrack")}, {"merge", merge}, {"commands", Json::array({add})}},
			[this, merge, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				selectAdded({result.value.at("results").at(0).at("track").at("id").get<uint64_t>()});
				const Json set = {{"command", "channel.set"},
					{"parameters",
						{{"channel", result.value.at("results").at(0).at("channel").at("id")}, {"midiInput", "none"}}}};
				m_binding.send("history.transaction",
					{{"description", m_strings.text("undo.addTrack")}, {"merge", merge},
						{"commands", Json::array({set})}});
			});
	}

	namespace
	{
		// On the in-place editor's keyboard or lane headers in a row, or on its meter's clip indicator.
		bool onInPlacePart(const Rml::Element* target)
		{
			for (const Rml::Element* part = target; part != nullptr && part->GetTagName() != "listitem";
				part = part->GetParentNode())
				if (part->IsClassSet("track-keyboard") || part->IsClassSet("track-lane-headers") ||
					part->IsClassSet("track-clip")) // resets the meters
					return true;
			return false;
		}

		// On a control of a row, or on its automation tracks.
		bool onRowPart(const Rml::Element* target)
		{
			for (const Rml::Element* part = target; part != nullptr && part->GetTagName() != "listitem";
				part = part->GetParentNode())
				if (part->HasAttribute("control") || part->GetTagName() == "input" || part->IsClassSet("tree-toggle") ||
					part->IsClassSet("automation-rows") || part->IsClassSet("automation-toggle") ||
					part->IsClassSet("track-versions-toggle") || part->IsClassSet("in-place-toolbar-toggle"))
					return true;
			return false;
		}
	}

	void TrackList::mouseDown(Rml::Event& event)
	{
		// A height drag still under way at a press means that its release never reached the list's document, e.g. in
		// another window: the press ends it, with the heights it changed (#1131).
		if (m_drag == Drag::Height && event.GetParameter<int>("button", 0) == 0)
		{
			m_drag = Drag::None;
			endHeightDrag();
		}
		if (m_drag == Drag::LaneHeight && event.GetParameter<int>("button", 0) == 0)
		{
			m_drag = Drag::None;
			endLaneHeightDrag();
		}
		Rml::Element* target = event.GetTargetElement();
		m_soloHold.pressed(target);
		const Row* row = rowOf(target);
		if (row == nullptr)
			return;
		// The in-place editor's keyboard and lane headers in the row (#1766): a press on them is the editor's, to
		// play a pitch, zoom or open a lane's menu, not the row's to select, move or size.
		if (onInPlacePart(target))
			return;
		if (const std::optional<Lane> lane = headerAt(target))
		{
			headerDown(event, *lane);
			return;
		}
		if (event.GetParameter<int>("button", 0) == 0)
			m_selectedHeaders.clear();
		selectLane(event, laneAt(target));
		// A right click on a track that isn't selected selects it, for the context menu.
		const std::vector<uint64_t> tracks = selectedRows();
		const bool selected = std::find(tracks.begin(), tracks.end(), row->id) != tracks.end();
		if (event.GetParameter<int>("button", 0) == 1 && !selected)
			select({row->id});
		if (event.GetParameter<int>("button", 0) != 0)
			return;
		const auto y = event.GetParameter<float>("mouse_y", 0.0F);
		Rml::Element* edge = heightEdge(target, y);
		m_dragY = y;
		if (edge != nullptr && edge->IsClassSet("automation-row"))
		{
			m_drag = Drag::AutomationHeight;
			m_dragLane = laneAt(edge);
			m_dragHeight = m_display.automationHeight(m_dragLane);
			return;
		}
		if (onRowPart(target))
			return;
		m_dragTrack = row->id;
		if (edge != nullptr)
		{
			m_drag = Drag::Height;
			m_dragHeight = m_display.trackHeight(row->id);
			m_dragHeights = m_display.ownTrackHeights();
			m_dragTracks.clear();
			m_dragAll = held(event, "ctrl_key") || held(event, "meta_key");
		}
		else if (row->type != "bus") // the busses stay below the tracks
		{
			m_drag = Drag::Pressed;
		}
	}

	Rml::Element* TrackList::heightEdge(Rml::Element* target, float y) const
	{
		const Row* row = rowOf(target);
		if (row == nullptr || onInPlacePart(target))
			return nullptr;
		bool button = false;
		for (Rml::Element* part = target; part != nullptr && part != m_view && !button; part = part->GetParentNode())
		{
			button = part->GetTagName() == "button";
			if (part->IsClassSet("automation-row"))
				return (part->GetAbsoluteTop() + part->GetBox().GetSize(Rml::BoxArea::Border).y - y) / dpRatio() <=
						g_edge
					? part
					: nullptr;
		}
		if (onRowPart(target))
			return nullptr;
		// The lower edge of the track's own lane, above its automation tracks.
		Rml::Element* element = rowElement(row->id);
		const double bottom = ((element->GetAbsoluteTop() - y) / dpRatio()) +
			(m_display.trackHeight(row->id) * m_display.view().trackZoom);
		return bottom <= g_edge ? element : nullptr;
	}

	void TrackList::showHeightEdge(Rml::Element* edge)
	{
		if (m_edge.get() == edge)
			return;
		if (m_edge)
			setPointer(*m_edge.get(), "");
		m_edge.reset();
		if (edge == nullptr)
			return;
		setPointer(*edge, "resizeVertical");
		m_edge = edge->GetObserverPtr();
	}

	void TrackList::mouseMove(Rml::Event& event)
	{
		const auto y = event.GetParameter<float>("mouse_y", 0.0F);
		if (m_drag == Drag::None)
		{
			showHeightEdge(heightEdge(event.GetTargetElement(), y));
			return;
		}
		const double dy = (y - m_dragY) / dpRatio();
		if (m_drag == Drag::AutomationHeight)
		{
			// Until the button goes up, also in another window (as a track's, below).
			if (!m_root->IsPseudoClassSet("active"))
				m_drag = Drag::None;
			else
				m_display.setAutomationHeight(m_dragLane, m_dragHeight + (dy / m_display.view().trackZoom));
			return;
		}
		if (m_drag == Drag::LanePressed || m_drag == Drag::LaneMove || m_drag == Drag::LaneHeight)
		{
			// Until the button goes up, also in another window (as a track's, below).
			if (m_root->IsPseudoClassSet("active"))
			{
				headerMove(dy, y);
				return;
			}
			setClass(*m_dropLine, "shown", false);
			if (std::exchange(m_drag, Drag::None) == Drag::LaneHeight)
				endLaneHeightDrag();
			return;
		}
		if (m_drag == Drag::Height)
		{
			// The list learns that the button went up, e.g. in another window where no mouseup reaches it, from RmlUi
			// clearing :active: the drag ends then instead of resizing until the next press (#1258).
			if (!m_root->IsPseudoClassSet("active"))
			{
				m_drag = Drag::None;
				endHeightDrag();
				return;
			}
			// Only once it moves up or down: a track's height while its in-place editor is open is larger than its
			// own, which a press alone would make its own.
			if (dy == 0.0 && m_dragTracks.empty())
				return;
			const double height = m_dragHeight + (dy / m_display.view().trackZoom);
			if (m_dragAll)
			{
				// Every track's (reference manual p. 217), also those inside folded folders and those the track
				// visibility hides.
				std::vector<uint64_t> every;
				every.reserve(m_tracks.size());
				for (const Row& each : m_tracks)
					every.push_back(each.id);
				m_display.setTrackHeights(every, height);
				m_dragTracks.insert(every.begin(), every.end());
			}
			else
			{
				m_display.setTrackHeight(m_dragTrack, height);
				m_dragTracks.insert(m_dragTrack);
			}
			return;
		}
		if (m_drag == Drag::Pressed && std::abs(dy) < g_dragThreshold)
			return;
		if (m_drag == Drag::Pressed)
		{
			// Dragging a track that isn't selected moves it alone.
			const std::vector<uint64_t> tracks = selection();
			if (std::find(tracks.begin(), tracks.end(), m_dragTrack) == tracks.end())
				select({m_dragTrack});
			m_drag = Drag::Move;
		}
		std::tie(m_dropParent, m_dropBefore) = dropAt(y);
		// The line where they go: above the track they go before, or below the last track of the folder.
		double top = 0.0;
		const std::vector<uint64_t>& lanes = m_display.laneTracks();
		const std::vector<double>& tops = m_display.laneTops();
		if (const auto before = std::find(lanes.begin(), lanes.end(), m_dropBefore);
			m_dropBefore != 0 && before != lanes.end())
		{
			top = tops[static_cast<size_t>(before - lanes.begin())];
		}
		else
		{
			// After the last shown track inside the folder (or of the project).
			for (size_t lane = 0; lane < lanes.size() && !m_display.isBus(lanes[lane]); ++lane)
			{
				bool inside = m_dropParent == 0;
				for (uint64_t parent = m_tracks[m_index.at(lanes[lane])].parent; parent != 0 && !inside;
					parent = m_tracks[m_index.at(parent)].parent)
					inside = parent == m_dropParent;
				if (inside || lanes[lane] == m_dropParent)
					top = tops[lane + 1];
			}
		}
		m_dropLine->SetProperty(Rml::PropertyId::Top, dp(top - m_display.view().top));
		setClass(*m_dropLine, "shown", true);
	}

	void TrackList::mouseUp(Rml::Event& event)
	{
		const Drag drag = std::exchange(m_drag, Drag::None);
		if (alive())
			setClass(*m_dropLine, "shown", false);
		if (drag == Drag::Move)
			move(m_dropParent, m_dropBefore);
		if (drag == Drag::Height)
			endHeightDrag();
		if (drag == Drag::LaneHeight)
			endLaneHeightDrag();
		if (drag == Drag::LanePressed && alive() && !held(event, "ctrl_key") && !held(event, "meta_key") &&
			!held(event, "shift_key")) // a click on one of several selected lanes selects it alone
		{
			m_selectedHeaders = {{m_dragTrack, m_dragHeader}};
			showLaneSelection();
		}
		if (drag == Drag::LaneMove)
			moveLanes();
	}

	void TrackList::endHeightDrag()
	{
		// The engine keeps the heights with the project (trackLayout.set): those the drag changed from what the engine
		// has, of the tracks still there. Not the others, which another client may have removed or set since, and
		// nothing for a drag that changed none, which would make the project count as modified.
		Json heights = Json::array();
		for (const uint64_t track : m_dragTracks)
		{
			const auto before = m_dragHeights.find(track);
			const double height = m_display.ownHeight(track);
			if (m_index.count(track) != 0 && height != (before == m_dragHeights.end() ? g_trackHeight : before->second))
			{
				heights.push_back({{"track", track}, {"height", height}});
			}
		}
		m_dragHeights.clear();
		m_dragTracks.clear();
		if (!heights.empty())
			setLayout({{"heights", std::move(heights)}});
	}

	std::pair<uint64_t, uint64_t> TrackList::dropAt(float y) const
	{
		const std::vector<uint64_t>& lanes = m_display.laneTracks();
		const std::vector<double>& tops = m_display.laneTops();
		const double at = ((y - m_rows->GetAbsoluteTop()) / dpRatio()) + m_display.view().top;
		for (size_t lane = 0; lane < lanes.size(); ++lane)
		{
			// A track's row with its lanes and automation tracks' lanes (#99, #121).
			const size_t end = rowEnd(lane);
			if (!ownLane(lane) || at >= tops[end])
				continue;
			const Row& row = m_tracks[m_index.at(lanes[lane])];
			if (row.type == "bus") // below the last track
				return {0, 0};
			const double into = (at - tops[lane]) / (tops[end] - tops[lane]);
			// The middle of a folder's row: into the folder, last (reference manual p. 214).
			if (row.type == "folder" && into > 0.25 && into < 0.75)
				return {row.id, 0};
			if (into < 0.5 || end == lanes.size() || m_display.isBus(lanes[end]))
				return into < 0.5 ? std::pair{row.parent, row.id} : std::pair{row.parent, uint64_t{0}};
			// Below the middle: before the next shown track, in its folder, unless that is inside this one.
			const Row& next = m_tracks[m_index.at(lanes[end])];
			return {next.parent, next.id};
		}
		return {0, 0};
	}

	void TrackList::move(uint64_t parent, uint64_t before)
	{
		// Simulates the moves, so that each track.move's index counts the tracks as the moves before left them.
		std::map<uint64_t, std::vector<uint64_t>> children;
		for (const Row& row : m_tracks)
			if (row.type != "bus")
				children[row.parent].push_back(row.id);
		Json commands = Json::array();
		for (const uint64_t track : topSelection())
		{
			// Not into itself or a folder inside it.
			bool inside = track == parent;
			for (uint64_t up = parent; up != 0 && !inside; up = m_tracks[m_index.at(up)].parent)
				inside = up == track;
			if (inside || track == before)
				continue;
			const Row& row = m_tracks[m_index.at(track)];
			if ((row.type == "marker" || row.type == "tempo" || row.type == "signature") && parent != 0)
				continue;
			std::vector<uint64_t>& from = children[row.parent];
			from.erase(std::find(from.begin(), from.end(), track));
			std::vector<uint64_t>& to = children[parent];
			const auto at = before == 0 ? to.end() : std::find(to.begin(), to.end(), before);
			const auto index = at - to.begin();
			to.insert(at, track);
			commands.push_back(
				{{"command", "track.move"}, {"parameters", {{"track", track}, {"parent", parent}, {"index", index}}}});
		}
		transaction(m_strings.text("undo.moveTracks"), std::move(commands));
	}
}
