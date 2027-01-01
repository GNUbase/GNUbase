// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/sampleeditor.h"

#include "engine/audio/fades.h"
#include "engine/document/pitchsegments.h"
#include "engine/document/scaleassistant.h"
#include "engine/document/serialize.h"
#include "engine/document/snap.h"
#include "engine/dsp/warp.h"
#include "engine/midi/chords.h"
#include "engine/midi/functions.h"
#include "engine/midi/quantizesettings.h"
#include "engine/settings/usersettings.h"
#include "engine/time/tempomap.h"
#include "ui/canvas.h"
#include "ui/cursors.h"
#include "ui/localization.h"
#include "ui/stringtable.h"
#include "ui/timeformat.h"
#include "ui/timelinezoom.h"
#include "ui/toolbox.h"
#include "ui/wheel.h"
#include "ui/widgets.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlInput.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Factory.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <utility>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		constexpr std::array<std::pair<SampleTool, const char*>, 5> g_tools = {{
			{SampleTool::Range, "range"},
			{SampleTool::Draw, "draw"},
			{SampleTool::Zoom, "zoom"},
			{SampleTool::Play, "play"},
			{SampleTool::Scrub, "scrub"},
		}};
		constexpr std::array<const char*, 5> g_toolTitleIds = {
			"toolbar.rangeSelection", "toolbar.draw", "toolbar.zoom", "playMode.play", "playMode.scrub"};
		constexpr std::array<const char*, 5> g_toolIcons = {
			"tool-range", "tool-draw", "tool-zoom", "tool-audition", ""};

		// Set up Window Layout's parts (p. 614): the class the root gets while one is hidden.
		constexpr std::array<std::pair<const char*, const char*>, 3> g_layout = {{
			{"info", "sampleEditor.partInfo"},
			{"overview", "sampleEditor.partOverview"},
			{"regions", "sampleEditor.partRegions"},
		}};

		// The Range section's Select menu (p. 618), as sampleEditor.set's select names them.
		constexpr std::array<std::pair<const char*, const char*>, 4> g_selects = {{
			{"all", "sampleEditor.selectAll"},
			{"none", "sampleEditor.selectNone"},
			{"loop", "sampleEditor.selectInLoop"},
			{"event", "sampleEditor.selectEvent"},
		}};

		// The Beats filter's beat values (p. 638, #753), with the table ids of the labels the pop-up shows; a note
		// value has no id, since it reads the same in every language.
		constexpr std::array<std::pair<const char*, const char*>, 10> g_beats = {{
			{"off", "common.off"},
			{"1/1", ""},
			{"1/2", ""},
			{"1/4", ""},
			{"1/8", ""},
			{"1/16", ""},
			{"1/32", ""},
			{"1/4T", "note.quarterTriplet"},
			{"1/8T", "note.eighthTriplet"},
			{"1/16T", "note.sixteenthTriplet"},
		}};

		std::string beatLabel(const StringTable& strings, const std::string& beats)
		{
			for (const auto& [value, id] : g_beats)
				if (beats == value)
					return *id == '\0' ? beats : strings.text(id);
			return beats;
		}

		// The Hitpoints section's Create section (p. 638), as event.fromHitpoints names them.
		constexpr std::array<std::pair<const char*, const char*>, 7> g_creates = {{
			{"slices", "sampleEditor.createSlices"},
			{"groove", "sampleEditor.createGroove"},
			{"markers", "sampleEditor.createMarkers"},
			{"regions", "sampleEditor.createRegions"},
			{"events", "sampleEditor.createEvents"},
			{"warpMarkers", "sampleEditor.createWarpMarkers"},
			{"midiNotes", "sampleEditor.createMidiNotes"},
		}};

		// What the editor listens to in its root element, and in its document: drags that leave the root, and the
		// window's size.
		constexpr std::array<Rml::EventId, 7> g_rootEvents = {Rml::EventId::Mousedown, Rml::EventId::Click,
			Rml::EventId::Dblclick, Rml::EventId::Change, Rml::EventId::Dragstart, Rml::EventId::Dragend,
			Rml::EventId::Mousescroll};
		constexpr std::array<Rml::EventId, 5> g_documentEvents = {Rml::EventId::Mousemove, Rml::EventId::Mouseup,
			Rml::EventId::Resize, Rml::EventId::Keydown, Rml::EventId::Keyup};
		// And in the capture phase: the keys and the focus leaving a region's field, before the field takes them.
		constexpr std::array<Rml::EventId, 2> g_captureEvents = {Rml::EventId::Keydown, Rml::EventId::Blur};

		constexpr int64_t g_maxPixels = 65536; // media.peaks' limits
		constexpr int64_t g_maxColumnValues = 262144;
		constexpr double g_zoomStep = 2.0;
		constexpr double g_minScale = 1.0 / 16.0;     // frames per dp: zoomed in to 16 dp per frame
		constexpr double g_dragThreshold = 2.0;       // dp a hitpoint moves before a press drags it
		constexpr double g_minGridLineDistance = 4.0; // dp between grid lines, or none show
		constexpr double g_minGridWidth = 12.0;       // dp: adapt to zoom's finest note value is at least this wide
		constexpr size_t g_maxGridLines = 4096;
		constexpr std::array<std::pair<const char*, const char*>, 5> g_processes = {{
			{"cut", "menu.edit.cut"},
			{"copy", "menu.edit.copy"},
			{"paste", "menu.edit.paste"},
			{"delete", "menu.edit.delete"},
			{"insertSilence", "menu.edit.insertSilence"},
		}};

		// The Pitch section's Pitch Snap Mode (p. 674), as clip.movePitchSegments names its modes.
		constexpr std::array<std::pair<const char*, const char*>, 3> g_pitchSnaps = {{
			{"absolute", "sampleEditor.pitchAbsolute"},
			{"relative", "sampleEditor.pitchRelative"},
			{"off", "common.off"},
		}};
		// The Pitch section's Reset menu (Functions Menu, reference manual p. 686), as clip.resetPitchSegments names
		// what.
		constexpr std::array<std::pair<const char*, const char*>, 6> g_pitchResets = {{
			{"pitch", "sampleEditor.resetPitch"},
			{"curve", "sampleEditor.resetPitchCurve"},
			{"formant", "sampleEditor.resetFormant"},
			{"volume", "sampleEditor.resetVolume"},
			{"warp", "sampleEditor.resetWarp"},
			{"all", "sampleEditor.resetAll"},
		}};
		constexpr double g_leastPitchRange = 24.0;     // semitones that the display covers at least
		constexpr double g_leastPitchNameWidth = 40.0; // dp of a segment whose name always shows

		// The Scale Assistant's note and chord track mode names (reference manual pp. 661, 672).
		constexpr std::array<const char*, 12> g_noteIds = {"midiFunctions.noteC", "midiFunctions.noteCSharp",
			"midiFunctions.noteD", "midiFunctions.noteDSharp", "midiFunctions.noteE", "midiFunctions.noteF",
			"midiFunctions.noteFSharp", "midiFunctions.noteG", "midiFunctions.noteGSharp", "midiFunctions.noteA",
			"midiFunctions.noteASharp", "midiFunctions.noteB"};
		constexpr std::array<std::pair<const char*, const char*>, 3> g_chordTrackModes = {{
			{"chords", "chordTrack.chords"},
			{"scales", "chordTrack.scales"},
			{"chordsAndScales", "chordTrack.chordsAndScales"},
		}};

		std::string scaleTypeLabelId(const std::string& type)
		{
			std::string id = "midiFunctions.scale";
			if (!type.empty())
			{
				id += static_cast<char>(std::toupper(static_cast<unsigned char>(type.front())));
				id += type.substr(1);
			}
			return id;
		}

		const char* chordTrackModeLabelId(const std::string& mode)
		{
			for (const auto& [value, id] : g_chordTrackModes)
				if (mode == value)
					return id;
			return "chordTrack.chordsAndScales";
		}

		// The clip's free warp markers as the map clip.warpPitchSegments reads, from its start to its end.
		std::vector<engine::dsp::WarpPoint> pitchWarpMap(const Json& warp, int64_t length)
		{
			std::vector<engine::dsp::WarpPoint> map{{0.0, 0.0}};
			for (const Json& marker : warp.value("markers", Json::array()))
			{
				const double position = marker.at("position").get<double>();
				const double target = marker.at("target").get<double>();
				if (position < static_cast<double>(length) && target < static_cast<double>(length))
					map.push_back({position, target});
			}
			map.push_back({static_cast<double>(length), static_cast<double>(length)});
			std::sort(map.begin(), map.end(),
				[](const engine::dsp::WarpPoint& a, const engine::dsp::WarpPoint& b) { return a.source < b.source; });
			return map;
		}

		// How far a warp of a segment's edge may go, as clip.warpPitchSegments takes it: within the clip and the
		// stretch preset's real-time range between the markers around the edge. An edge at the clip's end is left to
		// the engine, so that the editor can say why it was refused.
		double limitWarpFrames(const std::vector<engine::ClipPitchSegment>& segments, size_t index, const Json& warp,
			int64_t length, const std::string& edge, double frames)
		{
			const engine::ClipPitchSegment& segment = segments[index];
			const int64_t position = edge == "start" ? segment.start : segment.end;
			if (position <= 0 || position >= length)
				return frames;
			const std::vector<engine::dsp::WarpPoint> map = pitchWarpMap(warp, length);
			const auto targetAt = [&map](int64_t at)
			{ return std::llround(engine::dsp::warpTarget(map, static_cast<double>(at))); };
			const int64_t base = targetAt(position);
			std::vector<std::pair<int64_t, int64_t>> others;
			for (const Json& marker : warp.value("markers", Json::array()))
			{
				const int64_t at = marker.at("position").get<int64_t>();
				if (at != position)
					others.emplace_back(at, marker.at("target").get<int64_t>());
			}
			const auto addAnchor = [&](int64_t at)
			{
				if (at <= 0 || at >= length ||
					std::any_of(others.begin(), others.end(),
						[at](const std::pair<int64_t, int64_t>& marker) { return marker.first == at; }))
					return;
				const int64_t target = targetAt(at);
				if (target > 0 && target < length)
					others.emplace_back(at, target);
			};
			if (edge == "start")
			{
				if (index > 0)
					addAnchor(segments[index - 1].start);
				addAnchor(segment.end);
			}
			else
			{
				addAnchor(segment.start);
				if (index + 1 < segments.size())
					addAnchor(segments[index + 1].end);
			}
			std::pair<int64_t, int64_t> lower{0, 0};
			std::pair<int64_t, int64_t> upper{length, length};
			for (const auto& marker : others)
			{
				if (marker.first < position && marker.first > lower.first)
					lower = marker;
				else if (marker.first > position && marker.first < upper.first)
					upper = marker;
			}
			const engine::dsp::StretchLimits limits = engine::dsp::stretchLimits(
				engine::dsp::stretchPresetFromString(warp.value("preset", std::string("quality")))
					.value_or(engine::dsp::StretchPreset::Quality),
				engine::dsp::StretchMode::RealTime);
			const double stretch = warp.value("stretch", 1.0);
			const auto before = static_cast<double>(position - lower.first);
			const auto after = static_cast<double>(upper.first - position);
			const double least = std::max({1.0, static_cast<double>(lower.second + 1),
				static_cast<double>(lower.second) + (limits.minRatio * before / stretch),
				static_cast<double>(upper.second) - (limits.maxRatio * after / stretch)});
			const double most = std::min({static_cast<double>(length - 1), static_cast<double>(upper.second - 1),
				static_cast<double>(lower.second) + (limits.maxRatio * before / stretch),
				static_cast<double>(upper.second) - (limits.minRatio * after / stretch)});
			const double low = std::ceil(least) - static_cast<double>(base);
			const double high = std::floor(most) - static_cast<double>(base);
			return low <= high ? std::clamp(frames, low, high) : 0.0;
		}

		std::string attribute(const Rml::Element& element, const char* name)
		{
			return element.GetAttribute<Rml::String>(name, "");
		}

		Rml::Element* withAttribute(Rml::Element* element, const char* name, const Rml::Element* stop)
		{
			for (; element != nullptr && element != stop; element = element->GetParentNode())
				if (element->HasAttribute(name))
					return element;
			return nullptr;
		}

		Rml::Element* withClass(Rml::Element* element, const char* name, const Rml::Element* stop)
		{
			for (; element != nullptr && element != stop; element = element->GetParentNode())
				if (element->IsClassSet(name))
					return element;
			return nullptr;
		}

		void setClass(Rml::Element* element, const char* name, bool set)
		{
			if (element != nullptr && element->IsClassSet(name) != set)
				element->SetClass(name, set);
		}

		// A widget's value from the engine, unless the user is dragging it.
		void setValue(Rml::Element* element, double value)
		{
			if (element != nullptr && !element->IsPseudoClassSet("active") &&
				std::abs(element->GetAttribute<double>("value", 0.0) - value) > 1e-6)
				element->SetAttribute("value", value);
		}

		bool modifier(const Rml::Event& event, const char* key)
		{
			return event.GetParameter<int>(key, 0) != 0;
		}

		void setInner(Rml::Element* element, const std::string& rml)
		{
			if (element != nullptr && element->GetInnerRML() != rml)
				element->SetInnerRML(rml);
		}

		Rml::Property percent(double value)
		{
			return {static_cast<float>(value), Rml::Unit::PERCENT};
		}

		Rml::Property dp(double value)
		{
			return {static_cast<float>(value), Rml::Unit::DP};
		}

		// A whole number, with nothing else but spaces around it.
		std::optional<int64_t> integer(const std::string& text)
		{
			const size_t first = text.find_first_not_of(' ');
			const size_t last = text.find_last_not_of(' ');
			if (first == std::string::npos)
				return std::nullopt;
			int64_t value = 0;
			const char* end = text.data() + last + 1;
			const auto [at, error] = std::from_chars(text.data() + first, end, value);
			if (error != std::errc() || at != end)
				return std::nullopt;
			return value;
		}

		// The clip's channels, as the info line's Format field says them.
		std::string channelsName(const StringTable& strings, int channels)
		{
			if (channels == 1)
				return strings.text("sampleEditor.mono");
			if (channels == 2)
				return strings.text("sampleEditor.stereo");
			return strings.plural("sampleEditor.channels", static_cast<uint64_t>(std::max(channels, 0)));
		}
	}

	SampleEditor::SampleEditor(EngineBinding& binding, const StringTable& strings, Rml::Element& root,
		std::function<int64_t()> playbackPosition)
		: m_binding(binding), m_strings(strings), m_userFrames(binding,
													  [this](int rate)
													  {
														  m_time.userFramesPerSecond = rate;
														  if (m_project.contains("audioEvents"))
															  render();
													  }),
		  m_root(root.GetObserverPtr()), m_playbackPosition(std::move(playbackPosition)),
		  m_closeEvent(g_dialogCloseEvent)
	{
		// The toolbar's, the info line's and the menus' text comes from the string table: what is built here is looked
		// up as it is built, and the markup below carries the ids of its own text in data-i18n and data-i18n-title
		// attributes, which ui::localize translates once it is in place.
		const auto text = [this](const char* id) { return Rml::StringUtilities::EncodeRml(m_strings.text(id)); };
		std::string tools;
		for (size_t i = 0; i < g_tools.size(); ++i)
			tools += std::string(R"(<button class="se-tool" se-tool=")") + g_tools[i].second + R"(">)" +
				text(g_toolTitleIds[i]) + "</button>";
		std::string layout;
		for (const auto& [part, id] : g_layout)
			layout +=
				std::string(R"(<button class="se-layout checked" layout=")") + part + R"(">)" + text(id) + "</button>";
		std::string info;
		for (const auto& [field, label] :
			std::vector<std::pair<const char*, const char*>>{{"format", "sampleEditor.fieldFormat"},
				{"length", "sampleEditor.fieldLength"}, {"selectionStart", "sampleEditor.fieldSelectionStart"},
				{"selectionEnd", "sampleEditor.fieldSelectionEnd"},
				{"selectionLength", "sampleEditor.fieldSelectionLength"}, {"zoom", "sampleEditor.fieldZoom"}})
			info += std::string(R"(<div class="info-field"><span class="info-label">)") + text(label) +
				R"(</span><span class="display" field=")" + field + R"(" data-i18n-user=""/></div>)";
		std::string selects;
		for (const auto& [select, id] : g_selects)
			selects += std::string(R"(<button class="se-select" select=")") + select + R"(">)" + text(id) + "</button>";
		std::string creates;
		std::string processes;
		for (const auto& [operation, id] : g_processes)
			processes += std::string(R"(<menuitem process=")") + operation + R"(">)" + text(id) + "</menuitem>";
		for (const auto& [create, id] : g_creates)
			creates += std::string(R"(<button class="se-create" create=")") + create + R"(">)" + text(id) + "</button>";
		const auto filter = [&text](const char* id, const char* label, const char* range)
		{
			return std::string(R"(<div class="se-filter"><span class="se-filter-label">)") + text(label) +
				R"(</span><slider id=")" + id + R"(" )" + range + "/></div>";
		};
		std::string beatsMenu;
		for (const auto& [value, id] : g_beats)
			beatsMenu += std::string(R"(<menuitem type="toggle" beats=")") + value + '"' +
				(std::string(value) == "off" ? " checked" : "") + ">" +
				Rml::StringUtilities::EncodeRml(*id == '\0' ? std::string(value) : m_strings.text(id)) + "</menuitem>";
		// The Hitpoints section (pp. 637-647), with the options of Convert Hitpoints to MIDI Notes (pp. 646-647).
		const std::string hitpoints =
			R"(<div class="section-header" data-i18n="sampleEditor.sectionHitpoints">Hitpoints</div>)"
			R"(<button id="se-edit-hitpoints" data-i18n="sampleEditor.editHitpoints">Edit Hitpoints</button>)" +
			filter("se-threshold", "sampleEditor.threshold", R"(min="-60" max="0" default="-60" step="0.5")") +
			filter("se-intensity", "sampleEditor.intensity", R"(min="0" max="1" default="0" step="0.01")") +
			filter("se-minimum-length", "sampleEditor.minimumLength", R"(min="0" max="1000" default="0" step="1")") +
			R"(<div class="se-filter"><span class="se-filter-label" data-i18n="sampleEditor.beats">Beats</span>)" +
			R"(<button id="se-beats" menu="se-beats-menu">)" + text("common.off") + R"(</button></div>)" +
			R"(<div class="se-filter off" id="se-beats-tolerance-row">)"
			R"(<span class="se-filter-label" data-i18n="sampleEditor.tolerance">Tolerance</span>)" +
			R"(<slider id="se-beats-tolerance" min="1" max="50" default="25" step="1"/></div>)" +
			R"(<button id="se-remove-hitpoints" data-i18n="sampleEditor.removeAll">Remove All</button>)" +
			R"(<div class="section-header" data-i18n="sampleEditor.sectionCreate">Create</div>)" + creates +
			R"(<div class="se-midi-options off">)"
			R"(<div class="section-header" data-i18n="sampleEditor.sectionMidiNotes">Convert Hitpoints to MIDI Notes</div>)"
			R"(<button class="se-velocity-mode checked" velocity-mode="dynamic" )"
			R"(data-i18n="sampleEditor.dynamicVelocity">Dynamic Velocity</button>)" +
			R"(<button class="se-velocity-mode" velocity-mode="fixed" )"
			R"(data-i18n="sampleEditor.fixedVelocity">Fixed Velocity</button>)" +
			R"(<div class="se-filter"><span class="se-filter-label" data-i18n="sampleEditor.fieldVelocity">Velocity</span>)"
			R"(<valuefield id="se-midi-velocity" min="1" max="127" default="100" value="100" step="1" decimals="0"/>)"
			R"(</div>)" +
			R"(<div class="se-filter"><span class="se-filter-label" data-i18n="sampleEditor.fieldPitch">Pitch</span>)"
			R"(<valuefield id="se-midi-pitch" min="0" max="127" default="36" value="36" step="1" decimals="0"/></div>)" +
			R"(<div class="se-filter"><span class="se-filter-label" data-i18n="sampleEditor.fieldLength">Length</span>)"
			R"(<valuefield id="se-midi-length" min="1" max="64" default="1" value="1" step="1" decimals="0" unit="/16"/>)"
			R"(</div>)" +
			R"(<button class="se-destination" destination="track" )"
			R"(data-i18n="sampleEditor.destinationTrack">First Selected Track</button>)" +
			R"(<button class="se-destination checked" destination="new" )"
			R"(data-i18n="sampleEditor.destinationNewTrack">New MIDI Track</button>)" +
			R"(<button class="se-destination" destination="clipboard" )"
			R"(data-i18n="sampleEditor.destinationClipboard">Project Clipboard</button>)" +
			R"(<button id="se-midi-ok" data-i18n="common.ok">OK</button>)" +
			R"(<button id="se-midi-cancel" data-i18n="common.cancel">Cancel</button></div>)";
		// The Warp section and the Definition's Auto Adjust and audio tempo (pp. 616, 648-656).
		const std::string warpSection =
			R"(<div class="section-header" data-i18n="sampleEditor.sectionWarp">)"
			R"(Warp</div><button id="se-musical" data-i18n="sampleEditor.musicalMode">Musical Mode</button>)"
			R"(<div class="se-filter"><span class="se-filter-label" data-i18n="sampleEditor.audioTempo">)"
			R"(Audio Tempo</span>)"
			R"(<valuefield id="se-audio-tempo" min="1" max="999" default="120" value="120" step="0.01" decimals="2"/>)"
			R"(</div><button id="se-auto-adjust" data-i18n="sampleEditor.autoAdjust">Auto Adjust</button>)"
			R"(<button id="se-free-warp" data-i18n="warpMode.freeWarp">Free Warp</button>)"
			R"(<button id="se-warp-reset" data-i18n="sampleEditor.reset">Reset</button>)";
		// The Pitch section (pp. 659-689).
		const std::string pitchSection =
			R"(<div class="section-header" data-i18n="sampleEditor.sectionPitch">)"
			R"(Pitch</div><button id="se-pitch-bypass" data-i18n="sampleEditor.pitchBypass">Bypass Changes</button>)"
			R"(<button id="se-edit-pitch" data-i18n="sampleEditor.editPitch">Edit Pitch</button>)"
			R"(<div class="se-filter"><span class="se-filter-label" data-i18n="sampleEditor.snapMode">)"
			R"(Snap Mode</span><button id="se-pitch-snap" menu="se-pitch-snap-menu">)" +
			text("sampleEditor.pitchAbsolute") +
			R"(</button></div><button id="se-pitch-quantize" data-i18n="sampleEditor.correctPitch">)"
			R"(Correct Pitch</button>)"
			R"(<div class="se-filter"><span class="se-filter-label" data-i18n="sampleEditor.straightenCurve">)"
			R"(Straighten Curve</span>)"
			R"(<valuefield id="se-pitch-straighten" min="0" max="100" default="0" value="0" step="1" )"
			R"(decimals="0" unit="%"/></div>)"
			R"(<div class="se-filter"><span class="se-filter-label" data-i18n="sampleEditor.shiftFormant">)"
			R"(Shift Formant</span><slider id="se-pitch-formant" min="-100" max="100" default="0" value="0" step="1"/>)"
			R"(</div>)"
			R"(<div class="se-filter"><span class="se-filter-label" data-i18n="sampleEditor.pitchVolume">)"
			R"(Volume</span><slider id="se-pitch-volume" min="-24" max="24" default="0" value="0" step="0.1"/>)"
			R"(</div><button id="se-pitch-mute" data-i18n="sampleEditor.pitchMute">Mute</button>)"
			R"(<button id="se-pitch-reset" menu="se-pitch-reset-menu" data-i18n="sampleEditor.reset">Reset</button>)"
			R"(<button id="se-pitch-analyze" data-i18n="sampleEditor.reanalyze">Reanalyze Audio</button>)"
			R"(<button id="se-pitch-extract" data-i18n="sampleEditor.extractMidi">Extract MIDI</button>)"
			R"(<div class="section-header" data-i18n="sampleEditor.sectionScaleAssistant" )"
			R"(data-i18n-help="help.sampleEditor.scaleAssistant">Scale Assistant</div>)"
			R"(<button id="se-scale-use-editor" data-i18n="sampleEditor.useEditorScale" )"
			R"(data-i18n-help="help.sampleEditor.useEditorScale">Use Editor Scale</button>)"
			R"(<div class="se-filter"><span class="se-filter-label" data-i18n="sampleEditor.editorScale">)"
			R"(Editor Scale</span>)"
			R"(<button id="se-scale-root" menu="se-scale-root-menu" data-i18n-help="help.sampleEditor.editorScale">)" +
			text("midiFunctions.noteC") +
			R"(</button><button id="se-scale-type" menu="se-scale-type-menu" )"
			R"(data-i18n-help="help.sampleEditor.editorScale">)" +
			text("midiFunctions.scaleMajor") +
			R"(</button></div>)"
			R"(<button id="se-scale-suggestions" menu="se-scale-suggestions-menu" )"
			R"(data-i18n-help="help.sampleEditor.scaleSuggestions">)" +
			Rml::StringUtilities::EncodeRml(m_strings.text("sampleEditor.scaleSuggestions", {{"count", "0"}})) +
			R"(</button>)"
			R"(<button id="se-scale-use-chord" data-i18n="sampleEditor.useChordTrack" )"
			R"(data-i18n-help="help.sampleEditor.useChordTrack">Use Chord Track</button>)"
			R"(<div class="se-filter"><span class="se-filter-label" data-i18n="sampleEditor.chordTrackMode">)"
			R"(Chord Track Mode</span>)"
			R"(<button id="se-scale-chord-mode" menu="se-scale-chord-mode-menu" )"
			R"(data-i18n-help="help.sampleEditor.chordTrackMode">)" +
			text("chordTrack.chordsAndScales") +
			R"(</button></div>)"
			R"(<button id="se-scale-guides" data-i18n="sampleEditor.showScaleNoteGuides" )"
			R"(data-i18n-help="help.sampleEditor.showScaleNoteGuides">Show Scale Note Guides</button>)"
			R"(<button id="se-scale-snap" data-i18n="sampleEditor.snapPitchEditing" )"
			R"(data-i18n-help="help.sampleEditor.snapPitchEditing">Snap Pitch Editing</button>)"
			R"(<button id="se-scale-quantize" data-i18n="sampleEditor.quantizePitches" )"
			R"(data-i18n-help="help.sampleEditor.quantizePitches">Quantize Pitches</button>)";
		std::string scaleRoots;
		for (size_t i = 0; i < g_noteIds.size(); ++i)
			scaleRoots +=
				R"(<menuitem scale-root=")" + std::to_string(i) + R"(">)" + text(g_noteIds[i]) + "</menuitem>";
		std::string scaleTypes;
		for (const std::string& type : engine::midi::scaleTypeNames())
			scaleTypes +=
				R"(<menuitem scale-type=")" + type + R"(">)" + text(scaleTypeLabelId(type).c_str()) + "</menuitem>";
		std::string chordModes;
		for (const auto& [value, id] : g_chordTrackModes)
			chordModes += std::string(R"(<menuitem chord-track-mode=")") + value + R"(">)" + text(id) + "</menuitem>";
		std::string pitchSnaps;
		for (const auto& [value, id] : g_pitchSnaps)
			pitchSnaps += std::string(R"(<menuitem type="toggle" pitch-snap=")") + value + '"' +
				(m_pitchSnap == value ? " checked" : "") + ">" + Rml::StringUtilities::EncodeRml(m_strings.text(id)) +
				"</menuitem>";
		std::string pitchResets;
		for (const auto& [value, id] : g_pitchResets)
			pitchResets += std::string(R"(<menuitem pitch-reset=")") + value + R"(">)" +
				Rml::StringUtilities::EncodeRml(m_strings.text(id)) + "</menuitem>";
		// The Extract MIDI dialog (reference manual pp. 687-689).
		const std::string extractSection =
			R"(<div class="se-extract-options off">)"
			R"(<div class="section-header" data-i18n="sampleEditor.extractMidi">Extract MIDI</div>)"
			R"(<div class="section-header" data-i18n="sampleEditor.pitchExtractionMode">)"
			R"(Pitch Extraction Mode</div>)"
			R"(<button class="se-extract-mode checked" extract-pitch-mode="notes" )"
			R"(data-i18n="sampleEditor.pitchModeNotes">Just Notes</button>)"
			R"(<button class="se-extract-mode" extract-pitch-mode="staticPitchBend" )"
			R"(data-i18n="sampleEditor.pitchModeStaticBend">Notes and Static Pitchbend</button>)"
			R"(<button class="se-extract-mode" extract-pitch-mode="continuousPitchBend" )"
			R"(data-i18n="sampleEditor.pitchModeContinuousBend">Notes and Continuous Pitchbend</button>)"
			R"(<button class="se-extract-mode" extract-pitch-mode="noteExpressionPitchBend" )"
			R"(data-i18n="sampleEditor.pitchModeNoteExpBend">)"
			R"(Notes and Note Expression Pitchbend Curve</button>)"
			R"(<button class="se-extract-mode" extract-pitch-mode="noteExpressionTuning" )"
			R"(data-i18n="sampleEditor.pitchModeNoteExpTuning">)"
			R"(Notes and Note Expression Tuning Curve</button>)"
			R"(<div class="se-filter"><span class="se-filter-label" data-i18n="sampleEditor.pitchBendRange">)"
			R"(Pitchbend Range</span>)"
			R"(<valuefield id="se-extract-bend-range" min="1" max="24" default="2" value="2" step="1" decimals="0"/>)"
			R"(</div>)"
			R"(<div class="section-header" data-i18n="sampleEditor.volumeMode">Volume Mode</div>)"
			R"(<button class="se-extract-volume checked" extract-volume-mode="fixed" )"
			R"(data-i18n="sampleEditor.volumeModeFixed">Fixed Velocity</button>)"
			R"(<button class="se-extract-volume" extract-volume-mode="dynamic" )"
			R"(data-i18n="sampleEditor.volumeModeDynamic">Dynamic Velocity</button>)"
			R"(<button class="se-extract-volume" extract-volume-mode="controller" )"
			R"(data-i18n="sampleEditor.volumeModeController">Volume Controller Curve</button>)"
			R"(<button class="se-extract-volume" extract-volume-mode="noteExpressionController" )"
			R"(data-i18n="sampleEditor.volumeModeNoteExpController">)"
			R"(Note Expression Volume Controller Curve</button>)"
			R"(<button class="se-extract-volume" extract-volume-mode="noteExpressionVolume" )"
			R"(data-i18n="sampleEditor.volumeModeNoteExpVolume">Note Expression Volume Curve</button>)"
			R"(<div class="se-filter"><span class="se-filter-label" data-i18n="sampleEditor.fieldVelocity">)"
			R"(Velocity</span>)"
			R"(<valuefield id="se-extract-velocity" min="1" max="127" default="100" value="100" step="1" decimals="0"/>)"
			R"(</div>)"
			R"(<div class="se-filter"><span class="se-filter-label" data-i18n="sampleEditor.fieldController">)"
			R"(Controller</span>)"
			R"(<valuefield id="se-extract-controller" min="0" max="127" default="7" value="7" step="1" decimals="0"/>)"
			R"(</div>)"
			R"(<button class="se-extract-destination" extract-destination="track" )"
			R"(data-i18n="sampleEditor.destinationTrack">First Selected Track</button>)"
			R"(<button class="se-extract-destination checked" extract-destination="new" )"
			R"(data-i18n="sampleEditor.destinationNewTrack">New MIDI Track</button>)"
			R"(<button class="se-extract-destination" extract-destination="clipboard" )"
			R"(data-i18n="sampleEditor.destinationClipboard">Project Clipboard</button>)"
			R"(<button id="se-extract-ok" data-i18n="common.ok">OK</button>)"
			R"(<button id="se-extract-cancel" data-i18n="common.cancel">Cancel</button></div>)";
		// Auto-Scroll and the Preview section (p. 629).
		const std::string preview =
			R"(<button id="se-auto-scroll" title="Auto-Scroll" data-i18n-title="toolbar.autoScroll" )"
			R"(data-i18n="toolbar.autoScroll">Auto-Scroll</button>)"
			R"(<button id="se-audition" class="icon-only" title="Audition" data-i18n-title="editor.audition">)"
			R"(<svg class="icon" src="../icons/tool-audition.svg"/></button>)"
			R"(<button id="se-audition-loop" class="icon-only" title="Audition Loop" )"
			R"(data-i18n-title="editor.auditionLoop"><svg class="icon" src="../icons/transport-loop.svg"/></button>)"
			R"(<slider id="se-audition-volume" title="Audition Volume" data-i18n-title="editor.auditionVolume" )"
			R"(min="-40" max="0" default="0" step="0.5" value="0"/>)";
		root.SetInnerRML(R"(<div class="sample-editor empty"><div class="toolbar sample-editor-toolbar">)" + preview +
			tools +
			R"(<button id="se-zero-crossing" data-i18n="toolbar.snapZeroCrossing">Snap to Zero Crossing</button>)"
			R"(<button id="se-snap" command="edit.snap" title="Snap On/Off" data-i18n-title="toolbar.snap" )"
			R"(data-i18n="toolbar.section.snap">Snap</button>)"
			R"(<button id="se-show-grid" title="Show/Hide Grid" )"
			R"(data-i18n-title="sampleEditor.showGridTip" data-i18n="snapType.grid">Grid</button>)"
			R"(<button id="se-grid-type" menu="se-grid-type-menu" title="Grid Type" )"
			R"(data-i18n-title="toolbar.gridType">)" +
			text("gridType.bar") +
			R"(</button>)"
			R"(<button id="se-zoom-menu" menu="se-zoom-actions" data-i18n="menu.edit.zoom">Zoom</button>)"
			R"(<div id="toolbar-quantize" class="toolbar-quantize"/><div class="spacer"/>)" +
			layout + R"(</div><div class="info-line se-info">)" + info +
			R"(</div><div class="se-overview"><waveform class="se-overview-wave"/><div class="se-overview-event"/>)"
			R"(<div class="se-overview-selection"/><div class="se-overview-snap"/><div class="se-overview-view"/>)"
			R"(<div class="se-overview-cursor off"/>)"
			R"(</div><div class="se-body"><div class="se-inspector">)"
			R"(<div class="section-header" data-i18n="sampleEditor.sectionRange">Range</div>)" +
			selects +
			R"(<button id="se-set-locators" data-i18n="sampleEditor.setLocators">Set Locators to Selection Range</button>)"
			R"(<button id="se-locate" data-i18n="sampleEditor.locateSelection">Locate Selection</button>)"
			R"(<button id="se-loop" data-i18n="sampleEditor.loopSelection">Loop Selection</button>)"
			R"(<button id="se-create-sampler" data-i18n="sampleEditor.createSamplerTrack">Create Sampler Track</button>)"
			R"(<div class="section-header" data-i18n="sampleEditor.sectionProcess">Process</div>)"
			R"(<button id="se-basic-commands" menu="se-process-menu" )"
			R"(data-i18n="sampleEditor.basicCommands">Basic Commands</button>)"
			R"(<button id="se-processes" menu="se-processes-menu" )"
			R"(data-i18n="sampleEditor.processes">Processes</button>)"
			R"(<button audio-function="audio.detectSilence")"
			R"( onclick="gnubase.ui.command{command='audio.detectSilence'}" )"
			R"(data-i18n="sampleEditor.detectSilence">Detect Silence</button>)"
			R"(<button audio-function="audio.spectrumAnalyzer")"
			R"( onclick="gnubase.ui.command{command='audio.spectrumAnalyzer'}" )"
			R"(data-i18n="sampleEditor.spectrumAnalyzer">Spectrum Analyzer</button>)"
			R"(<button audio-function="audio.statistics")"
			R"( onclick="gnubase.ui.command{command='audio.statistics'}" )"
			R"(data-i18n="sampleEditor.statistics">Statistics</button>)"
			R"(<div id="se-process-message"/>)"
			R"(<button id="se-range-region" data-i18n="sampleEditor.rangeAsRegion">)"
			R"(Event or Range as Region</button>)" +
			R"(<button id="se-flatten" data-i18n="sampleEditor.flatten">Flatten</button>)" + hitpoints + warpSection +
			pitchSection + extractSection +
			R"(</div><div class="se-main"><div class="se-canvas"><div class="se-timeline">)"
			R"(<button id="se-level-menu" menu="se-level-units" data-i18n="sampleEditor.level">Level</button>)"
			R"(<ruler class="se-ruler"/>)"
			R"(<div class="se-zoom-spacer"/></div>)"
			R"(<div class="se-wave-area"><div class="se-level" data-i18n-user=""/><div class="se-display">)"
			R"(<div class="se-grid"/><waveform class="se-wave"/>)"
			R"(<div class="se-outside se-before"/><div class="se-outside se-after"/><div class="se-region-shown"/>)"
			R"(<div class="se-selection"/><div class="se-hitpoints"/><div class="se-warp-markers"/>)"
			R"(<div class="se-pitch"/>)"
			R"(<div class="se-snap-point"/><div class="se-region-handle" edge="start"/>)"
			R"(<div class="se-region-handle" edge="end"/><div class="se-half-axes"/><div class="se-cursor off"/></div>)"
			R"(<fader id="se-vertical-zoom" min="-6" max="0" default="0" step="0.1"/></div>)"
			R"(<div class="se-scroll-controls"><slider id="se-scroll" min="0" max="1" default="0" step="0.01"/>)"
			R"(<slider id="se-horizontal-zoom" min="0" max="1" default="0" step="0.01"/></div></div>)"
			R"(<div class="se-regions"><div class="toolbar se-regions-toolbar">)"
			R"(<button id="se-add-region" data-i18n="sampleEditor.addRegion">Add Region</button>)"
			R"(<button id="se-remove-region" data-i18n="sampleEditor.removeRegion">Remove Region</button>)"
			R"(<button id="se-select-region" data-i18n="sampleEditor.selectRegion">Select Region</button>)"
			R"(<button id="se-play-region" data-i18n="sampleEditor.playRegion">Play Region</button>)"
			R"(</div><div class="se-region-list"/></div>)"
			R"(</div></div><menu id="se-process-menu">)" +
			processes +
			R"(</menu><menu id="se-processes-menu">)"
			R"(<menuitem command="audio.processFadeIn" data-i18n="audioProcess.fadeIn">Fade In</menuitem>)"
			R"(<menuitem command="audio.processFadeOut" data-i18n="audioProcess.fadeOut">Fade Out</menuitem>)"
			R"(<menuitem command="audio.processGain" data-i18n="audioProcess.gain">Gain</menuitem>)"
			R"(<menuitem command="audio.processInvertPhase" data-i18n="audioProcess.invertPhase">)"
			R"(Invert Phase</menuitem>)"
			R"(<menuitem command="audio.processNormalize" data-i18n="audioProcess.normalize">Normalize</menuitem>)"
			R"(<menuitem command="audio.processPitchShift" data-i18n="audioProcess.pitchShift">)"
			R"(Pitch Shift</menuitem>)"
			R"(<menuitem command="audio.processRemoveDcOffset" data-i18n="audioProcess.dcOffset">)"
			R"(Remove DC Offset</menuitem>)"
			R"(<menuitem command="audio.processResample" data-i18n="audioProcess.resample">Resample</menuitem>)"
			R"(<menuitem command="audio.processReverse" data-i18n="audioProcess.reverse">Reverse</menuitem>)"
			R"(<menuitem command="audio.processSilence" data-i18n="audioProcess.silence">Silence</menuitem>)"
			R"(<menuitem command="audio.processStereoFlip" data-i18n="audioProcess.stereoFlip">)"
			R"(Stereo Flip</menuitem>)"
			R"(<menuitem command="audio.processTimeStretch" data-i18n="audioProcess.timeStretch">)"
			R"(Time Stretch</menuitem><menuseparator/>)"
			R"(<menuitem command="window.offlineProcessing" data-i18n="menu.audio.offlineProcessing">)"
			R"(Offline Processing...</menuitem>)"
			R"(<menuitem command="audio.removeProcessing" data-i18n="audioProcess.remove">)"
			R"(Remove Processing</menuitem>)"
			R"(<menuitem command="audio.makeProcessingPermanent" data-i18n="audioProcess.makePermanent">)"
			R"(Make Processing Permanent</menuitem></menu>)"
			R"(<menu id="se-level-units">)"
			R"(<menuitem level-unit="percent" data-i18n="sampleEditor.percent">Percent</menuitem>)"
			R"(<menuitem level-unit="db" data-i18n="sampleEditor.decibels">dB</menuitem>)"
			R"(<menuitem id="se-half-axis" data-i18n="sampleEditor.halfLevelAxis">Show Half Level Axis</menuitem></menu>)"
			R"(<menu id="se-grid-type-menu"></menu>)"
			R"(<menu id="se-zoom-actions">)"
			R"(<menuitem zoom="in" data-i18n="menu.edit.zoomIn">Zoom In</menuitem>)"
			R"(<menuitem zoom="out" data-i18n="menu.edit.zoomOut">Zoom Out</menuitem>)"
			R"(<menuitem zoom="full" data-i18n="menu.edit.zoomFull">Zoom Full</menuitem>)"
			R"(<menuitem zoom="selection" data-i18n="menu.edit.zoomToSelection">Zoom to Selection</menuitem>)"
			R"(<menuitem zoom="selectionHorizontal" data-i18n="menu.edit.zoomToSelectionHorizontally">)"
			R"(Zoom to Selection (Horiz.)</menuitem>)"
			R"(<menuitem zoom="event" data-i18n="sampleEditor.zoomToEvent">Zoom to Event</menuitem>)"
			R"(<menuitem zoom="inVertical" data-i18n="menu.edit.zoomInVertically">Zoom In Vertically</menuitem>)"
			R"(<menuitem zoom="outVertical" data-i18n="menu.edit.zoomOutVertically">Zoom Out Vertically</menuitem>)"
			R"(<menuitem zoom="inWaveform" data-i18n="sampleEditor.zoomInWaveform">)"
			R"(Zoom In On Waveform Vertically</menuitem>)"
			R"(<menuitem zoom="outWaveform" data-i18n="sampleEditor.zoomOutWaveform">)"
			R"(Zoom Out Of Waveform Vertically</menuitem>)"
			R"(<menuitem zoom="undo" data-i18n="menu.edit.undoZoom">Undo Zoom</menuitem>)"
			R"(<menuitem zoom="redo" data-i18n="menu.edit.redoZoom">Redo Zoom</menuitem></menu>)" +
			R"(<menu id="se-beats-menu">)" + beatsMenu + R"(</menu><menu id="se-pitch-snap-menu">)" + pitchSnaps +
			R"(</menu><menu id="se-pitch-reset-menu">)" + pitchResets + R"(</menu>)" +
			R"(<menu id="se-scale-root-menu">)" + scaleRoots + R"(</menu><menu id="se-scale-type-menu">)" + scaleTypes +
			R"(</menu><menu id="se-scale-chord-mode-menu">)" + chordModes +
			R"(</menu><menu id="se-scale-suggestions-menu"></menu></div>)");
		// The markup's own text is in data-i18n and data-i18n-title attributes, which translate now that it is in
		// place.
		localize(root, m_strings);
		std::vector<ToolboxItem> toolboxItems;
		toolboxItems.reserve(g_tools.size());
		for (size_t i = 0; i < g_tools.size(); ++i)
			toolboxItems.push_back({g_tools[i].second, m_strings.text(g_toolTitleIds[i]), g_toolIcons[i],
				std::string(g_toolIcons[i]).empty() ? m_strings.text(g_toolTitleIds[i]) : std::string()});
		if (Rml::Element* display = root.QuerySelector(".se-display"))
			m_toolbox = std::make_unique<Toolbox>(m_binding, *display, "se-toolbox", "se-tool", toolboxItems,
				[this](const std::string& name)
				{
					for (const auto& [tool, each] : g_tools)
						if (name == each)
							setTool(tool);
				});
		for (const Rml::EventId event : g_rootEvents)
			root.AddEventListener(event, this);
		for (const Rml::EventId event : g_documentEvents)
			root.GetOwnerDocument()->AddEventListener(event, this);
		for (const Rml::EventId event : g_captureEvents)
			root.AddEventListener(event, this, true);
		setTool(SampleTool::Range);

		for (const char* event : {"history.changed", "project.reset", "quantize.changed", "snap.changed"})
			m_subscriptions.push_back(m_binding.on(event,
				[this, reset = std::string(event) == "project.reset"](const engine::Event& changed)
				{
					cancelQuestion();
					if (changedOnly(changed, {"channel.changed", "bus.volume.changed", "bus.sections.changed"}))
						return; // a step that changed only channels or a bus's volume, which it doesn't show (#1881)
					requestProject();
					if (reset)
						requestView(); // a new project closes the editor
				}));
		m_subscriptions.push_back(m_binding.on("sampleEditor.changed",
			[this](const engine::Event& event)
			{
				cancelQuestion();
				m_view = event.data;
				show();
			}));
		m_subscriptions.push_back(m_binding.on("scaleAssistant.changed",
			[this](const engine::Event& event)
			{
				const auto same = [&](const char* key)
				{ return m_view.value(key, Json()) == event.data.value(key, Json()); };
				if (m_view.contains("scale") && same("useEditorScale") && same("scale") && same("useChordTrack") &&
					same("chordTrackMode") && same("showScaleNoteGuides") && same("snapPitchEditing"))
					return;
				requestView();
			}));
		m_subscriptions.push_back(m_binding.on("job.finished",
			[this](const engine::Event& event)
			{
				const Json& job = event.data.at("job");
				// A hitpoint detection of the edited clip that failed, its own or the automatic one after an import
				// or a recording, says why (#2313): hitpoints edited meanwhile stay, and Remove All and Edit
				// Hitpoints detect them again (reference manual p. 638).
				// The same for finding the notes of its audio (#183).
				if (job.at("kind") == "clip.detectHitpoints" || job.at("kind") == "clip.detectPitch")
				{
					// One that succeeds, such as the one the hint asks for, takes the message away again.
					Rml::Element* message = m_root ? m_root->QuerySelector("#se-process-message") : nullptr;
					if (!hasEvent() || job.at("object") != m_view.value("clip", Json(0)))
						return;
					if (job.at("state") == "failed" && job.at("kind") == "clip.detectPitch")
						setInner(message,
							localizedRml(m_strings, "sampleEditor.pitchDetectionFailed",
								{{"error", job.at("error").get<std::string>()}}));
					else if (job.at("state") == "failed")
						setInner(message,
							localizedRml(m_strings, "sampleEditor.hitpointDetectionFailed",
								{{"error", job.at("error").get<std::string>()}}));
					else if (job.at("state") == "done")
						setInner(message, "");
					return;
				}
				if (job.at("id") != m_processJob)
					return;
				m_processJob = 0;
				m_drawSamples.clear();
				if (job.at("state") == "done" && m_processParameters.at("operation") == "draw" &&
					m_processParameters.at("event") == m_event)
					m_binding.send("sampleEditor.set",
						{{"selectionStart", m_processParameters.at("start")},
							{"selectionEnd", m_processParameters.at("end")}});
				setInner(m_root ? m_root->QuerySelector("#se-process-message") : nullptr,
					Rml::StringUtilities::EncodeRml(
						job.at("error").is_string() ? job.at("error").get<std::string>() : ""));
				render();
			}));
		m_subscriptions.push_back(m_binding.on("audition.changed",
			[this](const engine::Event& event)
			{
				m_auditioned = event.data.at("mode") == "play" ? event.data.at("clip").get<uint64_t>() : 0;
				// Another client may have started the loop, which the toggle then shows.
				m_auditionLoop = m_auditionLoop || (auditioning() && event.data.value("loop", false));
				renderAudition();
			}));
		m_subscriptions.push_back(
			m_binding.on("transport.changed", [this](const engine::Event& event) { followTransport(event.data); }));
		m_subscriptions.push_back(m_binding.on("settings.changed",
			[this](const engine::Event& event)
			{
				const Json& values = event.data.at("values");
				if (const auto value = values.find(engine::settings::g_editingOnProcessingSharedClips.name);
					value != values.end())
					takeSharedCopies(*value, true);
			}));
		m_binding.send("settings.get", {{"key", engine::settings::g_editingOnProcessingSharedClips.name}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					takeSharedCopies(result.value.at("value"), false);
			});
		m_binding.send("transport.get", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					followTransport(result.value);
			});
		for (const char* event : {"media.peaksProgress", "media.peaksReady"})
			m_subscriptions.push_back(m_binding.on(event,
				[this](const engine::Event& event)
				{
					if (event.data.at("media") == m_media)
					{
						ask(false);
						ask(true);
					}
				}));
		requestView();
		requestProject();
	}

	SampleEditor::~SampleEditor()
	{
		try
		{
			stopAudition(); // ends with the editor
		}
		catch (const std::exception&) // NOLINT(bugprone-empty-catch): nothing to do about it while it goes
		{
		}
		if (m_question)
		{
			m_question->RemoveEventListener(m_closeEvent, this);
			m_question->GetOwnerDocument()->Close();
		}
		if (Rml::Element* root = m_root.get())
		{
			for (const Rml::EventId event : g_rootEvents)
				root->RemoveEventListener(event, this);
			for (const Rml::EventId event : g_documentEvents)
				root->GetOwnerDocument()->RemoveEventListener(event, this);
			for (const Rml::EventId event : g_captureEvents)
				root->RemoveEventListener(event, this, true);
		}
	}

	bool SampleEditor::isProcessCommand(const std::string& command)
	{
		return std::any_of(g_processes.begin(), g_processes.end(),
			[&](const auto& item) { return command == std::string("edit.") + item.first; });
	}

	bool SampleEditor::canProcess() const
	{
		return hasEvent() && m_selectionStart < m_selectionEnd && !m_processPending && m_processJob == 0 && !m_question;
	}

	void SampleEditor::process(const std::string& operation)
	{
		if (canProcess())
			sendProcess(
				{{"event", m_event}, {"operation", operation}, {"start", m_selectionStart}, {"end", m_selectionEnd}});
	}

	void SampleEditor::takeSharedCopies(const Json& value, bool fromChange)
	{
		if (!value.is_string())
			return;
		if (fromChange)
			m_sharedCopiesKnown = true;
		else if (m_sharedCopiesKnown)
			return;
		m_sharedCopies = value.get<std::string>();
	}

	void SampleEditor::cancelQuestion()
	{
		++m_processEpoch;
		if (m_question)
		{
			auto* dialog = m_question->GetOwnerDocument();
			m_question->RemoveEventListener(g_dialogCloseEvent, this);
			m_question.reset();
			closeDialog(*dialog, "cancel");
			m_drawSamples.clear();
			renderDraw();
		}
	}

	void SampleEditor::sendProcess(const Json& parameters)
	{
		m_processPending = true;
		// Keep the clicked menu item enabled until its default action has closed the menu.
		setInner(m_root->QuerySelector("#se-process-message"), "");
		m_binding.send("sampleEditor.process", parameters,
			[this, alive = std::weak_ptr<bool>(m_alive), epoch = m_processEpoch, parameters = parameters](
				const engine::Result& result)
			{
				if (alive.expired())
					return;
				m_processPending = false;
				if (result.ok())
				{
					m_processJob = result.value.at("job").at("id").get<uint64_t>();
					m_processParameters = parameters;
				}
				else if (epoch == m_processEpoch && result.error == "choose sharedCopies: newVersion or all")
				{
					// On Processing Shared Clips answers the question in advance (reference manual pp. 1597-1598).
					if (m_sharedCopies == "createNewVersion" || m_sharedCopies == "processExistingClip")
					{
						Json answered = parameters;
						answered["sharedCopies"] = m_sharedCopies == "createNewVersion" ? "newVersion" : "all";
						sendProcess(answered);
						return;
					}
					const auto path = std::filesystem::u8path(m_root->GetOwnerDocument()->GetSourceURL())
										  .replace_filename("sample-editor-shared-copy.rml");
					if (auto* dialog = m_root->GetContext()->LoadDocument(path.generic_u8string()))
					{
						m_processParameters = parameters;
						m_question = dialog->GetObserverPtr();
						dialog->AddEventListener(g_dialogCloseEvent, this);
						dialog->Show(Rml::ModalFlag::Modal);
					}
				}
				else if (epoch == m_processEpoch)
				{
					setInner(
						m_root->QuerySelector("#se-process-message"), Rml::StringUtilities::EncodeRml(result.error));
				}
				if (!result.ok() && !m_question)
					m_drawSamples.clear();
				render();
			});
	}

	void SampleEditor::setTool(SampleTool tool)
	{
		m_tool = tool;
		Rml::Element* root = m_root.get();
		if (root == nullptr)
			return;
		Rml::ElementList buttons;
		root->QuerySelectorAll(buttons, ".se-tool");
		const char* name = "range";
		for (const auto& [each, eachName] : g_tools)
			if (each == tool)
				name = eachName;
		for (Rml::Element* button : buttons)
			setClass(button, "checked", attribute(*button, "se-tool") == name);
		if (Rml::Element* editor = root->QuerySelector(".sample-editor"))
			editor->SetAttribute("tool", name);
		if (m_toolbox)
			m_toolbox->check(name);
	}

	// ponytail: reads the whole project after every change, as the MIDI editors do.
	void SampleEditor::requestProject()
	{
		if (m_loading)
		{
			m_stale = true;
			return;
		}
		m_loading = true;
		m_binding.projectReads().read(
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired())
					return;
				m_loading = false;
				if (result.ok())
				{
					m_project = result.value;
					m_time = projectTime(m_project, m_userFrames.framesPerSecond());
					requestView(); // the view has the event's new section, or that it is gone
				}
				if (std::exchange(m_stale, false))
					requestProject();
			});
	}

	void SampleEditor::requestView()
	{
		m_binding.send("sampleEditor.get", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_view = result.value;
				show();
			});
	}

	void SampleEditor::show()
	{
		if (m_view.empty() || !m_project.contains("audioEvents"))
			return;
		if (m_drag == Drag::VolumeCurve &&
			(m_view.at("event") != m_event || m_view.at("media") != m_media || m_view.at("offset") != m_offset ||
				m_view.at("eventLength") != m_eventLength || audioEvent() == nullptr ||
				audioEvent()->at("volumeCurve") != m_curveBefore ||
				engine::volumeGain(audioEvent()->value("volume", 0.0)) != m_curveGain))
			m_drag = Drag::None;
		if (m_view.at("event") != m_event || (m_drag == Drag::Draw && m_view.at("media") != m_media))
		{
			if (m_drag == Drag::Draw)
				m_drag = Drag::None;
			m_drawSamples.clear();
		}
		if (m_view.at("event").get<uint64_t>() != m_event)
		{
			m_sliceEnd = 0;
			m_pitchSelection.clear();
			m_pitchHandle.clear();
			m_pitchEdge.clear();
			m_pitchHandlePressX = 0.0;
			m_pitchHandleValue = 0.0;
			m_pitchHandleActive = false;
			m_pitchSplitAt.reset();
			m_pitchGlue.clear();
			m_pitchControl = false;
			m_pitchPendingStart.reset();
			m_scaleSuggestions = Json::array();
			m_scaleSuggestionKey.clear();
			m_scaleSuggestionRows.clear();
			if (m_drag == Drag::Pitch)
				m_drag = Drag::None;
		}
		m_event = m_view.at("event").get<uint64_t>();
		if (const auto clip = m_view.at("clip").get<uint64_t>(); clip != m_clip)
		{
			stopAudition(); // the button is another clip's now
			m_clip = clip;
		}
		m_media = m_view.at("media").get<uint64_t>();
		m_length = m_view.at("length").get<int64_t>();
		m_offset = m_view.at("offset").get<int64_t>();
		m_eventLength = m_view.at("eventLength").get<int64_t>();
		m_clipStart = m_view.at("clipStart").get<int64_t>();
		m_ratio = m_view.at("ratio").get<double>();
		m_selectionStart = m_view.at("selectionStart").get<int64_t>();
		m_selectionEnd = m_view.at("selectionEnd").get<int64_t>();
		// Without a snap point of its own inside it, the event snaps at its start (p. 626).
		m_snapPoint = static_cast<double>(m_offset);
		for (const Json& event : m_project.at("audioEvents"))
			if (event.at("id") == m_event && event.contains("snapPoint") && !event.at("snapPoint").is_null())
			{
				const auto point = event.at("snapPoint").get<int64_t>();
				if (point >= m_offset && point < m_offset + m_eventLength)
					m_snapPoint = static_cast<double>(point);
			}
		if (hasEvent() && m_fitted != m_event && !(displayWidth() > 0.0) && m_root)
		{
			render();                                     // shows the display
			m_root->GetOwnerDocument()->UpdateDocument(); // lays it out, so that it knows its width
		}
		if (hasEvent() && m_fitted != m_event && displayWidth() > 0.0)
		{
			m_fitted = m_event;
			m_scale = 0.0;
			m_gain = 1.0;
			m_zoomUndo.clear();
			m_zoomRedo.clear();
			fit(0.0, static_cast<double>(m_length)); // Zoom Full, as clip-based zoom has it (p. 623)
		}
		render();
		ask(false);
		ask(true);
	}

	float SampleEditor::dpRatio() const
	{
		const Rml::Context* context = m_root ? m_root->GetContext() : nullptr;
		return context == nullptr ? 1.0F : context->GetDensityIndependentPixelRatio();
	}

	double SampleEditor::displayWidth() const
	{
		Rml::Element* display = m_root ? m_root->QuerySelector(".se-display") : nullptr;
		return display != nullptr ? display->GetClientWidth() / dpRatio() : 0.0;
	}

	double SampleEditor::frameAt(const Rml::Event& event) const
	{
		Rml::Element* display = m_root->QuerySelector(".se-display");
		const double x = (event.GetParameter<float>("mouse_x", 0.0F) - display->GetAbsoluteLeft()) / dpRatio();
		return std::clamp(m_start + (x * m_scale), 0.0, static_cast<double>(m_length));
	}

	// Where a drag of this kind is: the range's edges, a region's edges and the snap point go to the grid with Snap On.
	double SampleEditor::draggedFrame(const Rml::Event& event, Drag drag) const
	{
		const double frame = frameAt(event);
		return drag == Drag::Range || drag == Drag::Region || drag == Drag::SnapPoint ? snapFrame(frame) : frame;
	}

	int64_t SampleEditor::projectSample(double frame) const
	{
		return m_clipStart + std::llround(frame * m_ratio);
	}

	std::pair<int64_t, int64_t> SampleEditor::rangeOrEvent() const
	{
		if (m_selectionStart < m_selectionEnd)
			return {m_selectionStart, m_selectionEnd};
		return {m_offset, m_offset + m_eventLength};
	}

	const Json* SampleEditor::region(uint64_t id) const
	{
		if (!m_project.contains("clips"))
			return nullptr;
		for (const Json& clip : m_project.at("clips")) // in the project, not a copy
			if (clip.at("id") == m_view.value("clip", Json(0)))
				for (const Json& each : clip.at("regions"))
					if (each.at("id") == id)
						return &each;
		return nullptr;
	}

	const Json* SampleEditor::clip() const
	{
		if (!m_project.contains("clips"))
			return nullptr;
		for (const Json& each : m_project.at("clips")) // in the project, not a copy
			if (each.at("id") == m_view.value("clip", Json(0)))
				return &each;
		return nullptr;
	}

	double SampleEditor::sampleRate() const
	{
		for (const Json& media : m_project.value("media", Json::array()))
			if (media.at("id") == m_media)
				return media.at("sampleRate").get<double>();
		return 48000.0;
	}

	void SampleEditor::fit(double from, double to)
	{
		const double width = displayWidth();
		if (!(width > 0.0) || !(to > from))
			return;
		setZoom({from, std::max((to - from) / width, g_minScale), m_gain});
	}

	void SampleEditor::zoom(double factor, double around)
	{
		const double width = displayWidth();
		if (!(width > 0.0) || !hasEvent())
			return;
		const double full = static_cast<double>(m_length) / width;
		const double scale = std::clamp(m_scale / factor, g_minScale, std::max(full, g_minScale));
		const double start = std::clamp(around - ((around - m_start) * scale / m_scale), 0.0,
			std::max(0.0, static_cast<double>(m_length) - (width * scale)));
		setZoom({start, scale, m_gain});
	}

	void SampleEditor::setZoom(std::array<double, 3> view, bool remember)
	{
		const std::array<double, 3> before = {m_start, m_scale, m_gain};
		if (view == before)
			return;
		if (remember && m_scale > 0.0)
		{
			m_zoomUndo.push_back(before);
			m_zoomRedo.clear();
		}
		m_start = view[0];
		m_scale = view[1];
		m_gain = view[2];
		render();
		ask(false);
	}

	void SampleEditor::wheel(Rml::Event& event)
	{
		Rml::Element* target = event.GetTargetElement();
		if (!hasEvent() || !(m_scale > 0.0) ||
			(withClass(target, "se-display", m_root.get()) == nullptr &&
				withClass(target, "se-ruler", m_root.get()) == nullptr))
			return;
		const double turned = wheelTurn(event); // a wheel or trackpad turned across scrolls too
		if (modifier(event, "ctrl_key") || modifier(event, "meta_key"))
		{
			zoom(std::pow(TimelineZoom<double>::g_wheelZoom, -turned), frameAt(event));
		}
		else
		{
			// Scrolling is no step of the zoom history, as in the project window.
			const double visible = displayWidth() * m_scale;
			setZoom({std::clamp(m_start + (turned * TimelineZoom<double>::g_wheelScroll * visible), 0.0,
						 std::max(0.0, static_cast<double>(m_length) - visible)),
						m_scale, m_gain},
				false);
		}
		event.StopPropagation();
	}

	bool SampleEditor::canZoom(const std::string& action) const
	{
		if (action == "undo" || action == "redo")
			return hasEvent() && !(action == "undo" ? m_zoomUndo : m_zoomRedo).empty();
		return hasEvent();
	}

	void SampleEditor::zoomAction(const std::string& action)
	{
		if (!hasEvent())
			return;
		if (action == "undo" || action == "redo")
		{
			auto& from = action == "undo" ? m_zoomUndo : m_zoomRedo;
			auto& to = action == "undo" ? m_zoomRedo : m_zoomUndo;
			if (!from.empty())
			{
				to.push_back({m_start, m_scale, m_gain});
				const auto view = from.back();
				from.pop_back();
				setZoom(view, false);
			}
			return;
		}
		if (action == "in" || action == "out")
		{
			m_binding.send("transport.get", Json::object(),
				[this, alive = std::weak_ptr<bool>(m_alive), event = m_event,
					factor = action == "in" ? g_zoomStep : 1.0 / g_zoomStep](const engine::Result& result)
				{
					if (alive.expired() || !result.ok() || !hasEvent() || m_event != event || !(m_ratio > 0.0))
						return;
					const double width = displayWidth();
					if (!(width > 0.0) || !(m_scale > 0.0))
						return;
					const double frame = std::clamp(
						(result.value.at("position").get<double>() - static_cast<double>(m_clipStart)) / m_ratio, 0.0,
						static_cast<double>(m_length));
					const double full = static_cast<double>(m_length) / width;
					const double scale = std::clamp(m_scale / factor, g_minScale, std::max(full, g_minScale));
					setZoom({frame - (width * scale / 2.0), scale, m_gain});
				});
			return;
		}
		if (action == "full" || action == "selection")
			fit(0.0, static_cast<double>(m_length));
		else if (action == "event")
			fit(static_cast<double>(m_offset), static_cast<double>(m_offset + m_eventLength));
		else if (action == "selectionHorizontal")
			fit(static_cast<double>(m_selectionStart), static_cast<double>(m_selectionEnd));
		else
			setZoom({m_start, m_scale,
				std::clamp(m_gain * (action == "inVertical" || action == "inWaveform" ? 2.0 : 0.5), 1.0, 64.0)});
	}

	void SampleEditor::reveal(double from, double to)
	{
		const double visible = displayWidth() * m_scale;
		if (!(visible > 0.0) || (from >= m_start && to <= m_start + visible))
			return;
		// In the middle, or from its start if it is longer than the display.
		const double start = to - from < visible ? from - ((visible - (to - from)) / 2.0) : from;
		m_start = std::clamp(start, 0.0, std::max(0.0, static_cast<double>(m_length) - visible));
		render();
		ask(false);
	}

	void SampleEditor::auditionClip(int64_t from, std::optional<int64_t> to, bool loop)
	{
		Json parameters = {{"clip", m_clip}, {"position", std::clamp<int64_t>(from, 0, m_length)}};
		if (to)
			parameters["end"] = *to;
		if (loop)
			parameters["loop"] = true;
		if (m_auditionLevel < 1.0)
			parameters["level"] = m_auditionLevel;
		m_auditioned = m_clip; // before audition.changed says so, so that closing the editor meanwhile ends it
		renderAudition();
		m_binding.send("audition.start", parameters,
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || result.ok() || !m_root)
					return;
				m_auditioned = 0;
				renderAudition();
				setInner(m_root->QuerySelector("#se-process-message"), Rml::StringUtilities::EncodeRml(result.error));
			});
	}

	// The Audition button (p. 629): the selection range or else the event, once or with Audition Loop until the next
	// click, whoever started what plays.
	void SampleEditor::audition()
	{
		if (auditioning())
		{
			m_binding.send("audition.stop");
			return;
		}
		setInner(m_root->QuerySelector("#se-process-message"), "");
		const auto [start, end] = rangeOrEvent();
		auditionClip(start, end, m_auditionLoop);
	}

	void SampleEditor::stopAudition()
	{
		if (auditioning())
			m_binding.send("audition.stop");
	}

	void SampleEditor::renderAudition()
	{
		Rml::Element* root = m_root.get();
		if (root == nullptr)
			return;
		setClass(root->QuerySelector("#se-audition"), "checked", auditioning());
		setClass(root->QuerySelector("#se-audition-loop"), "checked", m_auditionLoop);
	}

	void SampleEditor::followTransport(const Json& status)
	{
		m_playing = status.at("playing").get<bool>();
		moveCursor(status.at("position").get<int64_t>());
		if (!m_playing || !m_playbackPosition)
			m_position.reset();
		else if (!m_position)
			m_position = m_binding.watch<int64_t>(
				m_root.get(), m_playbackPosition, [this](const int64_t& sample) { moveCursor(sample); });
	}

	void SampleEditor::moveCursor(int64_t sample)
	{
		m_cursor = sample;
		renderCursor();
		if (!m_autoScroll || !m_playing || !hasEvent() || !(m_ratio > 0.0))
			return;
		// Page Scroll (p. 316): the cursor goes on at the left edge once it is out of view.
		const double frame = static_cast<double>(m_cursor - m_clipStart) / m_ratio;
		const double visible = displayWidth() * m_scale;
		if (!(visible > 0.0) || frame < 0.0 || frame > static_cast<double>(m_length) ||
			(frame >= m_start && frame < m_start + visible))
			return;
		setZoom({std::min(frame, std::max(0.0, static_cast<double>(m_length) - visible)), m_scale, m_gain}, false);
	}

	// The project cursor in the display and the overview (p. 628), where the event's mapping puts it in the clip.
	void SampleEditor::renderCursor()
	{
		Rml::Element* root = m_root.get();
		Rml::Element* cursor = root != nullptr ? root->QuerySelector(".se-cursor") : nullptr;
		Rml::Element* overview = root != nullptr ? root->QuerySelector(".se-overview-cursor") : nullptr;
		if (cursor == nullptr || overview == nullptr)
			return;
		const double frame = m_ratio > 0.0 ? static_cast<double>(m_cursor - m_clipStart) / m_ratio : -1.0;
		const bool shown = hasEvent() && m_scale > 0.0 && frame >= 0.0 && frame <= static_cast<double>(m_length);
		setClass(cursor, "off", !shown);
		setClass(overview, "off", !shown);
		if (!shown)
			return;
		cursor->SetProperty(Rml::PropertyId::Left, dp((frame - m_start) / m_scale));
		overview->SetProperty(Rml::PropertyId::Left, percent(frame / static_cast<double>(m_length) * 100.0));
	}

	void SampleEditor::render()
	{
		Rml::Element* root = m_root.get();
		Rml::Element* editor = root != nullptr ? root->QuerySelector(".sample-editor") : nullptr;
		if (editor == nullptr)
			return;
		renderDraw();
		renderVolume();
		renderCursor();
		renderAudition();
		setClass(editor, "empty", !hasEvent());
		const double full = std::max(g_minScale, static_cast<double>(m_length) / std::max(1.0, displayWidth()));
		const double scrollRoom = std::max(0.0, static_cast<double>(m_length) - (displayWidth() * m_scale));
		setValue(root->QuerySelector("#se-scroll"), scrollRoom > 0.0 ? m_start / scrollRoom : 0.0);
		setValue(root->QuerySelector("#se-horizontal-zoom"),
			full > g_minScale && m_scale > 0.0 ? std::log(full / m_scale) / std::log(full / g_minScale) : 0.0);
		setValue(root->QuerySelector("#se-vertical-zoom"), -std::log2(m_gain));
		renderAxes();
		Rml::ElementList items;
		root->QuerySelectorAll(items, "#se-basic-commands, #se-process-menu [process]");
		for (Rml::Element* item : items)
		{
			if (canProcess())
				item->RemoveAttribute("disabled");
			else
				item->SetAttribute("disabled", true);
		}
		bool zeroCrossing = false;
		if (m_project.contains("snap"))
			zeroCrossing = m_project.at("snap").value("zeroCrossing", false);
		setClass(root->QuerySelector("#se-zero-crossing"), "checked", zeroCrossing);
		renderSnap();
		// The Hitpoints section: Edit Hitpoints and the clip's filters, the minimum length in milliseconds.
		setClass(root->QuerySelector("#se-edit-hitpoints"), "checked", m_editHitpoints);
		setClass(editor, "edit-hitpoints", m_editHitpoints);
		if (const Json* item = hasEvent() ? clip() : nullptr; item != nullptr && item->contains("hitpointFilter"))
		{
			const Json& filter = item->at("hitpointFilter");
			setValue(root->QuerySelector("#se-threshold"), filter.at("threshold").get<double>());
			setValue(root->QuerySelector("#se-intensity"), filter.at("intensity").get<double>());
			setValue(root->QuerySelector("#se-minimum-length"),
				std::round(filter.at("minimumLength").get<double>() * 1000.0 / sampleRate()));
			const std::string beats = filter.value("beats", "off");
			setInner(root->QuerySelector("#se-beats"), Rml::StringUtilities::EncodeRml(beatLabel(m_strings, beats)));
			setClass(root->QuerySelector("#se-beats-tolerance-row"), "off", beats == "off");
			setValue(root->QuerySelector("#se-beats-tolerance"), filter.value("beatsTolerance", 25.0));
			Rml::ElementList beatItems;
			root->QuerySelectorAll(beatItems, "#se-beats-menu menuitem");
			for (Rml::Element* menuItem : beatItems)
			{
				const bool checked = attribute(*menuItem, "beats") == beats;
				if (!checked && menuItem->HasAttribute("checked"))
					menuItem->RemoveAttribute("checked");
				else if (checked && !menuItem->HasAttribute("checked"))
					menuItem->SetAttribute("checked", "");
			}
		}

		// The info line (p. 614): the clip's format and length, the selection range and the zoom, in sample frames.
		const auto field = [root](const char* name, const std::string& text)
		{ setInner(root->QuerySelector(std::string(".se-info [field=") + name + "]"), text); };
		std::string format;
		for (const Json& media : m_project.value("media", Json::array()))
			if (media.at("id") == m_media && hasEvent())
				format = std::to_string(std::lround(media.at("sampleRate").get<double>())) + " Hz, " +
					channelsName(m_strings, media.at("channels").get<int>());
		field("format", format);
		field("length", hasEvent() ? std::to_string(m_length) : "");
		const bool selection = m_selectionStart < m_selectionEnd;
		field("selectionStart", selection ? std::to_string(m_selectionStart) : "");
		field("selectionEnd", selection ? std::to_string(m_selectionEnd) : "");
		field("selectionLength", selection ? std::to_string(m_selectionEnd - m_selectionStart) : "");
		const double samplesPerPixel = m_scale / dpRatio();
		field("zoom",
			hasEvent() && m_scale > 0.0 ? Rml::StringUtilities::EncodeRml(m_strings.text("sampleEditor.zoomValue",
											  {{"value", Rml::CreateString("%.2f", samplesPerPixel)}}))
										: std::string());
		if (!hasEvent() || !(m_scale > 0.0))
		{
			renderGrid();
			renderRegions();
			renderHitpoints();
			renderWarp();
			renderPitch();
			return;
		}

		// The overview (p. 615): the whole clip, with the event, the selection, the snap point and what the
		// display shows, in percent of the clip.
		const auto length = static_cast<double>(m_length);
		const auto span = [length](Rml::Element* element, double from, double to)
		{
			if (element == nullptr)
				return;
			element->SetProperty(Rml::PropertyId::Left, percent(from / length * 100.0));
			element->SetProperty(Rml::PropertyId::Width, percent(std::max(0.0, to - from) / length * 100.0));
		};
		span(root->QuerySelector(".se-overview-event"), static_cast<double>(m_offset),
			static_cast<double>(m_offset + m_eventLength));
		span(root->QuerySelector(".se-overview-selection"), static_cast<double>(m_selectionStart),
			static_cast<double>(m_selectionEnd));
		span(root->QuerySelector(".se-overview-view"), m_start, m_start + (displayWidth() * m_scale));
		span(root->QuerySelector(".se-overview-snap"), m_snapPoint, m_snapPoint);
		if (Rml::Element* wave = root->QuerySelector(".se-overview-wave"))
		{
			Rml::Element* overview = root->QuerySelector(".se-overview");
			const double width = overview != nullptr ? overview->GetClientWidth() / dpRatio() : 0.0;
			wave->SetAttribute("start", 0.0);
			wave->SetAttribute("scale", width > 0.0 ? length / width : 1.0);
			wave->SetAttribute("media", m_media);
		}

		// The waveform display (pp. 621-622): the event's edges (Show Clips and Events), the selection range, the
		// region selected in the list and the snap point, in dp from the display's left.
		const auto at = [this](double frame) { return (frame - m_start) / m_scale; };
		const auto place = [&](Rml::Element* element, double from, double to)
		{
			if (element == nullptr)
				return;
			element->SetProperty(Rml::PropertyId::Left, dp(at(from)));
			element->SetProperty(Rml::PropertyId::Width, dp(std::max(0.0, at(to) - at(from))));
		};
		if (Rml::Element* wave = root->QuerySelector(".se-wave"))
		{
			wave->SetAttribute("start", m_start);
			wave->SetAttribute("scale", m_scale);
			wave->SetAttribute("media", m_media);
			wave->SetAttribute("gain", m_gain);
		}
		renderGrid();
		place(root->QuerySelector(".se-before"), m_start, static_cast<double>(m_offset));
		place(root->QuerySelector(".se-after"), static_cast<double>(m_offset + m_eventLength),
			std::max(length, m_start + (displayWidth() * m_scale)));
		place(root->QuerySelector(".se-selection"), static_cast<double>(m_selectionStart),
			static_cast<double>(m_selectionEnd));
		setClass(root->QuerySelector(".se-selection"), "off", !selection && m_drag != Drag::Range);
		if (m_drag == Drag::Range)
			place(root->QuerySelector(".se-selection"), std::min(m_pressed, m_dragged), std::max(m_pressed, m_dragged));
		const double snap = m_drag == Drag::SnapPoint ? m_dragged : m_snapPoint;
		place(root->QuerySelector(".se-snap-point"), snap, snap);
		const Json* shown = region(m_region);
		setClass(root->QuerySelector(".se-region-shown"), "off", shown == nullptr);
		if (shown != nullptr)
			place(root->QuerySelector(".se-region-shown"), shown->at("start").get<double>(),
				shown->at("end").get<double>());
		for (const char* edge : {"start", "end"})
		{
			Rml::Element* handle = root->QuerySelector(std::string(".se-region-handle[edge=") + edge + "]");
			setClass(handle, "off", shown == nullptr);
			if (shown != nullptr)
				place(handle,
					m_drag == Drag::Region && m_regionEdge == edge ? m_dragged : shown->at(edge).get<double>(),
					m_drag == Drag::Region && m_regionEdge == edge ? m_dragged : shown->at(edge).get<double>());
		}
		renderRegions();
		renderHitpoints();
		renderWarp();
		renderPitch();
	}

	engine::SnapSettings SampleEditor::snapSettings() const
	{
		return engine::snapSettingsFrom(m_project.value("snap", Json::object()), engine::SnapSettings{}, true);
	}

	// The project's grid at the display's zoom: its tempo and signatures, quantize settings and frame rates, as the
	// project window's event display has it.
	engine::SnapGrid SampleEditor::snapGrid(engine::GridFormat format) const
	{
		engine::SnapGrid grid;
		grid.tempo = m_time.tempo;
		grid.signatures = m_time.signatures;
		grid.sampleRate = m_time.sampleRate;
		grid.quantize = engine::midi::quantizeSettingsFromJson(m_project.value("quantize", Json::object()));
		grid.frameRate = format == engine::GridFormat::UserFrames
			? time::FrameRate{m_time.userFramesPerSecond, false, false}
			: m_time.frameRate;
		grid.startTime = m_time.startTime;
		// Adapt to zoom (reference manual p. 107): the finest note value, down to a 64th, at least g_minGridWidth
		// wide at the tempo at the display's left edge; zoomed out, bars.
		const double secondsPerDp = m_scale * m_ratio / m_time.sampleRate;
		if (secondsPerDp > 0.0)
		{
			const double left = static_cast<double>(std::max<int64_t>(0, projectSample(m_start))) / m_time.sampleRate;
			const double quarter = 60.0 / m_time.tempo.bpmAt(m_time.tempo.toTicks(left));
			for (time::Ticks step = 2 * time::g_ticksPerQuarter; step >= time::g_ticksPerQuarter / 16; step /= 2)
				if (static_cast<double>(step) / static_cast<double>(time::g_ticksPerQuarter) * quarter / secondsPerDp >=
					g_minGridWidth)
					grid.zoomStep = step;
		}
		return grid;
	}

	// A clip frame snapped to the project's grid with Snap On (pp. 630-631), in the event's clip-to-project mapping:
	// the grid lines are positions in the project, so frames between them go to the nearest one. The other events,
	// markers and the cursor don't attract in this editor, and Grid Relative has no earlier position to keep a
	// distance from, so each snap type with a grid snaps to the nearest line.
	double SampleEditor::snapFrame(double frame) const
	{
		const engine::SnapSettings snap = snapSettings();
		if (!snap.on || !hasEvent() || !(m_ratio > 0.0))
			return frame;
		engine::SnapTarget target;
		target.position = projectSample(frame);
		target.range = -1; // no magnets in range
		const time::Samples snapped =
			time::toSamples(engine::snap(snap, snapGrid(snap.format), target), m_time.tempo, m_time.sampleRate);
		return std::clamp(static_cast<double>(snapped - m_clipStart) / m_ratio, 0.0, static_cast<double>(m_length));
	}

	// Snap On/Off, Show/Hide Grid and the Grid Type menu with the grid types of the project's ruler format.
	void SampleEditor::renderSnap()
	{
		Rml::Element* root = m_root.get();
		if (root == nullptr)
			return;
		const engine::SnapSettings snap = snapSettings();
		setClass(root->QuerySelector("#se-snap"), "checked", snap.on);
		setClass(root->QuerySelector("#se-show-grid"), "checked", m_showGrid);
		Rml::Element* menu = root->GetOwnerDocument()->GetElementById("se-grid-type-menu");
		if (menu == nullptr)
			return;
		if (!m_gridMenuFormat || *m_gridMenuFormat != snap.format)
		{
			std::string items;
			for (const engine::GridType type : engine::gridTypes(snap.format))
				items += std::string(R"(<menuitem grid-type=")") + engine::gridTypeName(type) + R"(">)" +
					Rml::StringUtilities::EncodeRml(m_strings.text(gridTypeMessageId(type))) + "</menuitem>";
			menu->SetInnerRML(items);
			m_gridMenuFormat = snap.format;
		}
		for (int i = 0; i < menu->GetNumChildren(); ++i)
		{
			Rml::Element* item = menu->GetChild(i);
			const bool checked = attribute(*item, "grid-type") == engine::gridTypeName(snap.grid());
			if (!checked && item->HasAttribute("checked"))
				item->RemoveAttribute("checked");
			else if (checked && !item->HasAttribute("checked"))
				item->SetAttribute("checked", "");
		}
		setInner(root->QuerySelector("#se-grid-type"),
			Rml::StringUtilities::EncodeRml(m_strings.text(gridTypeMessageId(snap.grid()))));
	}

	// The grid in the waveform display (p. 630): a line at each grid line of the project's grid type that lies in
	// the clip, at its place in the event's mapping. Grid lines closer than g_minGridLineDistance are left out, as
	// in the project window. Rebuilt only when the lines change.
	void SampleEditor::renderGrid()
	{
		Rml::Element* shown = m_root ? m_root->QuerySelector(".se-grid") : nullptr;
		if (shown == nullptr)
			return;
		std::vector<double> lines; // clip frames
		if (m_showGrid && hasEvent() && m_scale > 0.0 && m_ratio > 0.0)
		{
			const engine::SnapSettings snap = snapSettings();
			const engine::GridType type = snap.grid();
			const engine::SnapGrid grid = snapGrid(snap.format);
			const double first = std::max(0.0, m_start);
			const double last = std::min(static_cast<double>(m_length), m_start + (displayWidth() * m_scale));
			const time::Samples from = std::max<time::Samples>(0, projectSample(first));
			const time::Samples to = projectSample(last);
			const auto samples = [this](const time::Position& line)
			{ return time::toSamples(line, m_time.tempo, m_time.sampleRate); };
			time::Position line = engine::nearestGridLine(type, grid, from);
			while (lines.size() < g_maxGridLines)
			{
				const time::Samples at = samples(line);
				if (at > to)
					break;
				const double frame = static_cast<double>(at - m_clipStart) / m_ratio;
				if (at >= from && frame >= first && frame <= last)
					lines.push_back(frame);
				// The line nearest a step on, so that swing and bars of other lengths stay on the grid.
				time::Position step = line;
				step.value += engine::gridStep(type, grid, at).value;
				time::Position next = engine::nearestGridLine(type, grid, samples(step));
				if (samples(next) <= at)
					next = step;
				if (static_cast<double>(samples(next) - at) / m_ratio / m_scale < g_minGridLineDistance)
				{
					lines.clear(); // too close to see apart: none
					break;
				}
				line = next;
			}
		}
		std::string rml;
		for (const double frame : lines)
			rml += R"(<div class="se-half-axis se-grid-line" style="left:)" +
				Rml::CreateString("%.2f", (frame - m_start) / m_scale) + R"(dp;"/>)";
		if (rml != m_gridRows)
		{
			shown->SetInnerRML(rml);
			m_gridRows = rml;
		}
	}

	void SampleEditor::renderAxes()
	{
		if (auto* ruler = dynamic_cast<Ruler*>(m_root->QuerySelector(".se-ruler")))
		{
			const TimeFormat format = timeFormatFromName(m_project.value("timeFormat", std::string("barsBeats")))
										  .value_or(TimeFormat::BarsBeats);
			ruler->setScale(rulerScale(format, m_time));
			ruler->SetAttribute("start",
				Rml::CreateString(
					"%.17g", (static_cast<double>(m_clipStart) + (m_start * m_ratio)) / m_time.sampleRate));
			ruler->SetAttribute("scale", Rml::CreateString("%.17g", m_scale * m_ratio / m_time.sampleRate));
		}
		int channels = 0;
		for (const Json& media : m_project.value("media", Json::array()))
			if (media.at("id") == m_media)
				channels = media.at("channels").get<int>();
		std::string levels;
		for (int channel = 0; channel < channels; ++channel)
		{
			levels += R"(<div class="se-level-channel text-small">)";
			for (int mark = 0; mark < 5; ++mark)
			{
				const double value = (1.0 - (0.5 * mark)) / m_gain;
				std::string label = Rml::CreateString("%.3g%%", value * 100.0);
				if (m_levelDb)
					label = value == 0.0 ? "-inf" : Rml::CreateString("%.3g dB", 20.0 * std::log10(std::abs(value)));
				levels += std::string(mark == 0 ? R"(<span class="se-level-top">)" : "<span>") + label + "</span>";
			}
			levels += "</div>";
		}
		setInner(m_root->QuerySelector(".se-level"), levels);
		std::string axes;
		if (m_halfAxis)
			for (int channel = 0; channel < channels; ++channel)
				for (const double level : {0.25, 0.75})
					axes += R"(<div class="se-half-axis" style="top:)" +
						Rml::CreateString("%.8g", (channel + level) * 100.0 / channels) + R"(%;"/> )";
		setInner(m_root->QuerySelector(".se-half-axes"), axes);
		setClass(m_root->QuerySelector("#se-half-axis"), "checked", m_halfAxis);
	}

	// The Warp section's switches and the audio tempo, and the clip's warp markers in the display: a line each
	// where its audio plays, with a handle at the bottom. The markers are rebuilt only when they change.
	void SampleEditor::renderWarp()
	{
		Rml::Element* root = m_root.get();
		Rml::Element* editor = root != nullptr ? root->QuerySelector(".sample-editor") : nullptr;
		if (editor == nullptr)
			return;
		setClass(editor, "free-warp", m_freeWarp);
		setClass(root->QuerySelector("#se-free-warp"), "checked", m_freeWarp);
		const Json* item = hasEvent() ? clip() : nullptr;
		const Json warp = item != nullptr ? item->value("warp", Json::object()) : Json::object();
		setClass(root->QuerySelector("#se-musical"), "checked", warp.value("musical", false));
		if (warp.value("tempo", 0.0) > 0.0)
			setValue(root->QuerySelector("#se-audio-tempo"), warp.at("tempo").get<double>());
		Rml::Element* shown = root->QuerySelector(".se-warp-markers");
		if (shown == nullptr)
			return;
		std::string rml;
		if (m_scale > 0.0)
			for (const Json& marker : warp.value("markers", Json::array()))
				rml += R"(<div class="se-warp-marker" marker=")" +
					std::to_string(marker.at("position").get<int64_t>()) + R"(" target=")" +
					std::to_string(marker.at("target").get<int64_t>()) +
					R"("><div class="se-warp-marker-line"/><div class="se-warp-marker-handle"/></div>)";
		if (rml != m_markerRows)
		{
			shown->SetInnerRML(rml);
			m_markerRows = rml;
		}
		for (int i = 0; i < shown->GetNumChildren(); ++i)
		{
			Rml::Element* marker = shown->GetChild(i);
			const auto position = std::stoll(attribute(*marker, "marker"));
			const double frame = m_drag == Drag::WarpMarker && position == m_marker
				? m_dragged
				: static_cast<double>(std::stoll(attribute(*marker, "target")));
			marker->SetProperty(Rml::PropertyId::Left, dp((frame - m_start) / m_scale));
		}
	}

	// The Warp section's buttons, Auto Adjust and Flatten (pp. 649-657). Auto Adjust takes the selection range,
	// or else the event.
	bool SampleEditor::clickWarp(const std::string& id)
	{
		if (!hasEvent())
			return false;
		const Json* item = clip();
		if (id == "se-musical")
		{
			const bool musical = item != nullptr && item->value("warp", Json::object()).value("musical", false);
			m_binding.send("clip.setWarp", {{"clip", m_view.at("clip")}, {"musical", !musical}});
		}
		else if (id == "se-auto-adjust")
		{
			const auto [from, to] = rangeOrEvent();
			m_binding.send(
				"clip.autoAdjust", {{"clip", m_view.at("clip")}, {"event", m_event}, {"start", from}, {"end", to}});
		}
		else if (id == "se-free-warp")
		{
			m_freeWarp = !m_freeWarp;
			m_editHitpoints = m_editHitpoints && !m_freeWarp;
			m_editPitch = m_editPitch && !m_freeWarp;
			render();
		}
		else if (id == "se-warp-reset")
		{
			m_binding.send("clip.removeWarpMarkers", {{"clip", m_view.at("clip")}});
		}
		else if (id == "se-flatten")
		{
			m_binding.send("event.flatten", {{"events", Json::array({m_event})}});
		}
		else
		{
			return false;
		}
		return true;
	}

	// Free Warp removes the marker clicked with a modifier key, under an eraser (pp. 654, 656); Edit Hitpoints inserts
	// one with Alt, under the pencil, and disables or enables the line clicked with Shift, under a cross (p. 640).
	void SampleEditor::showPointer(HeldModifiers keys, Rml::Element& target)
	{
		Rml::Element* root = m_root.get();
		Rml::Element* editor = root != nullptr ? root->QuerySelector(".sample-editor") : nullptr;
		if (editor == nullptr || m_drag != Drag::None)
			return;
		const auto [ctrl, alt, shift] = keys;
		const Rml::Element* hitpoint = withClass(&target, "se-hitpoint", root);
		std::string pointer;
		if (m_freeWarp && (shift || alt || ctrl) && withClass(&target, "se-warp-marker", root) != nullptr)
			pointer = "erase";
		else if (m_editHitpoints && hitpoint != nullptr && shift &&
			withClass(&target, "se-hitpoint-handle", root) == nullptr)
			pointer = "disable";
		else if (m_editHitpoints && hitpoint == nullptr && alt && withClass(&target, "se-display", root) != nullptr)
			pointer = "draw";
		else if (m_editPitch && alt && withClass(&target, "se-pitch-resize", root) != nullptr)
			pointer = "resize";
		setPointer(*editor, pointer);
	}

	// Free Warp's gestures in the display (pp. 654-656): a drag from anywhere inserts a warp marker there and moves it
	// to where it ends, a drag of a marker moves it, and a click on one with a modifier key removes it.
	void SampleEditor::pressWarp(Rml::Event& event, Rml::Element& target)
	{
		m_marker = -1;
		if (const Rml::Element* marker = withClass(&target, "se-warp-marker", m_root.get()))
		{
			const auto position = std::stoll(attribute(*marker, "marker"));
			if (event.GetParameter<int>("alt_key", 0) != 0 || event.GetParameter<int>("ctrl_key", 0) != 0 ||
				event.GetParameter<int>("shift_key", 0) != 0 || event.GetParameter<int>("meta_key", 0) != 0)
			{
				m_binding.send(
					"clip.removeWarpMarkers", {{"clip", m_view.at("clip")}, {"positions", Json::array({position})}});
				return;
			}
			m_marker = position;
			m_pressed = m_dragged = static_cast<double>(std::stoll(attribute(*marker, "target")));
		}
		m_drag = Drag::WarpMarker;
		render();
	}

	std::vector<engine::ClipPitchSegment> SampleEditor::clipPitchSegments() const
	{
		const Json* item = hasEvent() ? clip() : nullptr;
		if (item == nullptr || !item->contains("pitchSegments"))
			return {};
		return engine::pitchSegmentsFromJson(item->at("pitchSegments"), m_length);
	}

	std::vector<engine::ClipPitchSegment> SampleEditor::pitchSegments() const
	{
		std::vector<engine::ClipPitchSegment> segments = clipPitchSegments();
		segments.erase(std::remove_if(segments.begin(), segments.end(), [this](const engine::ClipPitchSegment& segment)
						   { return segment.end <= m_offset || segment.start >= m_offset + m_eventLength; }),
			segments.end());
		return segments;
	}

	void SampleEditor::detectPitch()
	{
		setInner(m_root->QuerySelector("#se-process-message"), "");
		m_binding.send("clip.detectPitch", {{"event", m_event}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && !result.ok() && m_root)
					setInner(
						m_root->QuerySelector("#se-process-message"), Rml::StringUtilities::EncodeRml(result.error));
			});
	}

	std::optional<Json> SampleEditor::withPitchSelection(Json parameters, bool byEvent) const
	{
		Json starts = Json::array();
		for (const engine::ClipPitchSegment& segment : pitchSegments())
		{
			const int64_t start = m_pitchPendingStart && segment.start == m_pitchPendingStart->first
				? m_pitchPendingStart->second
				: segment.start;
			if (m_pitchSelection.empty() || m_pitchSelection.count(start) != 0)
				starts.push_back(start);
		}
		if (starts.empty())
			return std::nullopt;
		if (byEvent)
			parameters["event"] = m_event;
		else
			parameters["clip"] = m_view.at("clip");
		parameters["segments"] = std::move(starts);
		return parameters;
	}

	void SampleEditor::sendPitch(const char* command, Json parameters)
	{
		if (std::optional<Json> all = withPitchSelection(std::move(parameters)))
			m_binding.send(command, std::move(*all));
	}

	// The Pitch section's buttons (pp. 659-661, 686). Edit Pitch finds the notes of an event that has none.
	bool SampleEditor::clickPitch(Rml::Element& target, const std::string& id)
	{
		Rml::Element* extract = m_root->QuerySelector(".se-extract-options");
		if (const Rml::Element* choice = withAttribute(&target, "extract-pitch-mode", m_root.get()))
		{
			Rml::ElementList choices;
			m_root->QuerySelectorAll(choices, ".se-extract-mode");
			for (Rml::Element* each : choices)
				setClass(each, "checked", each == choice);
			return true;
		}
		if (const Rml::Element* choice = withAttribute(&target, "extract-volume-mode", m_root.get()))
		{
			Rml::ElementList choices;
			m_root->QuerySelectorAll(choices, ".se-extract-volume");
			for (Rml::Element* each : choices)
				setClass(each, "checked", each == choice);
			return true;
		}
		if (const Rml::Element* choice = withAttribute(&target, "extract-destination", m_root.get()))
		{
			Rml::ElementList choices;
			m_root->QuerySelectorAll(choices, ".se-extract-destination");
			for (Rml::Element* each : choices)
				setClass(each, "checked", each == choice);
			return true;
		}
		if (hasEvent() && id == "se-pitch-extract" && extract != nullptr)
		{
			setClass(extract, "off", false);
			setInner(m_root->QuerySelector("#se-process-message"), "");
			return true;
		}
		if (id == "se-extract-cancel" && extract != nullptr)
		{
			setClass(extract, "off", true);
			return true;
		}
		if (id == "se-extract-ok" && extract != nullptr)
		{
			if (!hasEvent())
				return true;
			const auto number = [this](const char* selector)
			{
				const Rml::Element* field = m_root->QuerySelector(selector);
				return field != nullptr ? field->GetAttribute<double>("value", 0.0) : 0.0;
			};
			const Rml::Element* pitchMode = m_root->QuerySelector(".se-extract-mode.checked");
			const Rml::Element* volumeMode = m_root->QuerySelector(".se-extract-volume.checked");
			Json parameters = {{"event", m_event},
				{"pitchMode",
					pitchMode != nullptr ? attribute(*pitchMode, "extract-pitch-mode") : std::string("notes")},
				{"pitchBendRange", number("#se-extract-bend-range")},
				{"volumeMode",
					volumeMode != nullptr ? attribute(*volumeMode, "extract-volume-mode") : std::string("fixed")},
				{"velocity", number("#se-extract-velocity") / 127.0},
				{"controller", std::lround(number("#se-extract-controller"))}};
			if (m_root->QuerySelector(".se-extract-destination[extract-destination=track].checked") != nullptr)
			{
				const uint64_t track = firstSelectedMidiTrack();
				if (track == 0)
				{
					setInner(m_root->QuerySelector("#se-process-message"),
						Rml::StringUtilities::EncodeRml(m_strings.text("sampleEditor.selectMidiTrackFirst")));
					return true;
				}
				parameters["track"] = track;
			}
			if (m_root->QuerySelector(".se-extract-destination[extract-destination=clipboard].checked") != nullptr)
				parameters["clipboard"] = true;
			setClass(extract, "off", true);
			m_binding.send("clip.extractMidi", parameters,
				[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (!alive.expired() && !result.ok() && m_root)
						setInner(m_root->QuerySelector("#se-process-message"),
							Rml::StringUtilities::EncodeRml(result.error));
				});
			return true;
		}
		if (const Rml::Element* item = withAttribute(&target, "scale-root", m_root.get()))
		{
			if (hasEvent())
				m_binding.send("sampleEditor.set",
					{{"scale", {{"root", std::stoi(attribute(*item, "scale-root"))}, {"type", scaleType()}}}});
			return true;
		}
		if (const Rml::Element* item = withAttribute(&target, "scale-type", m_root.get()))
		{
			if (hasEvent())
				m_binding.send(
					"sampleEditor.set", {{"scale", {{"root", scaleRoot()}, {"type", attribute(*item, "scale-type")}}}});
			return true;
		}
		if (const Rml::Element* item = withAttribute(&target, "scale-suggestion-root", m_root.get()))
		{
			if (hasEvent())
				m_binding.send("sampleEditor.set",
					{{"scale",
						{{"root", std::stoi(attribute(*item, "scale-suggestion-root"))},
							{"type", attribute(*item, "scale-suggestion-type")}}}});
			return true;
		}
		if (const Rml::Element* item = withAttribute(&target, "chord-track-mode", m_root.get()))
		{
			if (hasEvent())
				m_binding.send("sampleEditor.set", {{"chordTrackMode", attribute(*item, "chord-track-mode")}});
			return true;
		}
		if (const Rml::Element* item = withAttribute(&target, "pitch-snap", m_root.get()))
		{
			m_pitchSnap = attribute(*item, "pitch-snap");
		}
		else if (const Rml::Element* resetItem = withAttribute(&target, "pitch-reset", m_root.get()))
		{
			sendPitch("clip.resetPitchSegments", {{"what", attribute(*resetItem, "pitch-reset")}});
		}
		else if (hasEvent() && id == "se-scale-use-editor")
		{
			m_binding.send("sampleEditor.set", {{"useEditorScale", !useEditorScale()}, {"useChordTrack", false}});
			return true;
		}
		else if (hasEvent() && id == "se-scale-use-chord")
		{
			m_binding.send("sampleEditor.set", {{"useChordTrack", !useChordTrack()}, {"useEditorScale", false}});
			return true;
		}
		else if (hasEvent() && id == "se-scale-guides")
		{
			m_binding.send("sampleEditor.set", {{"showScaleNoteGuides", !showScaleNoteGuides()}});
			return true;
		}
		else if (hasEvent() && id == "se-scale-snap")
		{
			m_binding.send("sampleEditor.set", {{"snapPitchEditing", !snapPitchEditing()}});
			return true;
		}
		else if (hasEvent() && id == "se-scale-quantize")
		{
			if (!scaleAssistantActive())
				return true;
			Json parameters = {{"snap", m_pitchSnap == "relative" ? std::string("relative") : std::string("absolute")}};
			parameters.update(scaleTargetParameters());
			const bool byEvent = useChordTrack() && !useEditorScale();
			if (std::optional<Json> all = withPitchSelection(std::move(parameters), byEvent))
				m_binding.send("clip.quantizePitchSegments", std::move(*all));
			return true;
		}
		else if (hasEvent() && id == "se-edit-pitch")
		{
			m_editPitch = !m_editPitch;
			m_editHitpoints = m_editHitpoints && !m_editPitch;
			m_freeWarp = m_freeWarp && !m_editPitch;
			if (m_editPitch && pitchSegments().empty())
				detectPitch();
		}
		else if (hasEvent() && id == "se-pitch-bypass")
		{
			const Json* current = clip();
			m_binding.send("clip.setPitchBypass",
				{{"clip", m_view.at("clip")}, {"bypass", current == nullptr || !current->value("pitchBypass", false)}});
		}
		else if (hasEvent() && id == "se-pitch-analyze")
		{
			detectPitch();
		}
		else if (id == "se-pitch-quantize")
		{
			sendPitch("clip.quantizePitchSegments");
		}
		else if (id == "se-pitch-mute")
		{
			bool allMuted = !pitchSegments().empty();
			for (const engine::ClipPitchSegment& segment : pitchSegments())
				if ((m_pitchSelection.empty() || m_pitchSelection.count(segment.start) != 0) && !segment.muted)
					allMuted = false;
			sendPitch("clip.setPitchSegmentMute", {{"muted", !allMuted}});
		}
		else
		{
			return false;
		}
		render();
		return true;
	}

	// A click on a segment selects it, with Shift adds it or takes it away, and a drag, with Shift too, moves it and
	// the others selected (p. 674). So what a click takes out of the selection goes only on release. A segment's
	// controls split it where clicked on its bottom edge (p. 669) or with Alt and a click above it, glue it to its
	// neighbour at its bottom corners (p. 670), and resize its start or end with Alt and a drag (p. 671).
	bool SampleEditor::pressPitch(const Rml::Event& event, Rml::Element& target)
	{
		const Rml::Element* root = m_root.get();
		const Rml::Element* segment = withClass(&target, "se-pitch-segment", root);
		if (segment == nullptr)
		{
			m_pitchSelection.clear();
			m_pitchSplitAt.reset();
			m_pitchGlue.clear();
			m_pitchControl = false;
			m_pitchPendingStart.reset();
			renderPitch();
			return false;
		}
		const int64_t start = std::stoll(attribute(*segment, "segment"));
		const bool alt = modifier(event, "alt_key");
		const bool plain =
			!modifier(event, "shift_key") && !modifier(event, "ctrl_key") && !modifier(event, "meta_key");
		const Rml::Element* glue = withClass(&target, "se-pitch-glue", root);
		const Rml::Element* split = withClass(&target, "se-pitch-split", root);
		const Rml::Element* resize = withClass(&target, "se-pitch-resize", root);
		const Rml::Element* tilt = withClass(&target, "se-pitch-tilt", root);
		const Rml::Element* range = withClass(&target, "se-pitch-range", root);
		const Rml::Element* anchor = withClass(&target, "se-pitch-anchor", root);
		m_pitchSplitAt.reset();
		m_pitchGlue.clear();
		m_pitchControl = false;
		m_pitchPendingStart.reset();
		m_pitchHandle.clear();
		m_pitchHandleActive = false;
		m_pitchHandleValue = 0.0;
		if (alt && resize != nullptr)
		{
			selectPitch(start);
			m_pitchHandle = "resize";
			m_pitchHandleActive = true;
			m_pitchEdge = attribute(*resize, "edge");
			m_pitchEdgeSegment = start;
			for (const engine::ClipPitchSegment& each : pitchSegments())
				if (each.start == start)
					m_dragged = static_cast<double>(m_pitchEdge == "start" ? each.start : each.end);
			m_drag = Drag::Pitch;
			renderPitch();
			return true;
		}
		if (alt && anchor != nullptr && plain)
		{
			selectPitch(start);
			sendPitch("clip.setPitchSegmentAnchor", {{"anchor", 0.5}});
			renderPitch();
			return true;
		}
		if (plain && (tilt != nullptr || (!alt && (resize != nullptr || range != nullptr || anchor != nullptr))))
		{
			m_pitchEdgeSegment = start;
			m_pitchHandleActive = false;
			m_pitchHandleStart = 0.0;
			m_pitchHandlePressX = event.GetParameter<float>("mouse_x", 0.0F);
			m_pitchHandleValue = 0.0;
			if (resize != nullptr)
			{
				m_pitchHandle = "warp";
				m_pitchEdge = attribute(*resize, "edge");
				m_pitchHandleStart = frameAt(event);
			}
			else if (tilt != nullptr)
			{
				m_pitchHandle = alt ? "rotate" : "tilt";
				m_pitchEdge = attribute(*tilt, "edge");
				m_pitchHandleStart = event.GetParameter<float>("mouse_y", 0.0F);
			}
			else if (range != nullptr)
			{
				m_pitchHandle = "range";
				m_pitchEdge = attribute(*range, "edge");
				for (const engine::ClipPitchSegment& each : pitchSegments())
					if (each.start == start)
						m_pitchHandleValue = m_pitchEdge == "start" ? each.straightenFrom : each.straightenTo;
			}
			else
			{
				m_pitchHandle = "anchor";
				for (const engine::ClipPitchSegment& each : pitchSegments())
					if (each.start == start)
						m_pitchHandleValue = each.anchor;
			}
		}
		std::set<int64_t> clicked = {start};
		if (modifier(event, "shift_key"))
		{
			clicked = m_pitchSelection;
			if (clicked.erase(start) == 0)
				clicked.insert(start);
			m_pitchSelection.insert(start);
		}
		else if (m_pitchSelection.count(start) == 0)
		{
			m_pitchSelection = clicked;
		}
		m_pitchClick = std::move(clicked);
		if (plain && !alt && (split != nullptr || glue != nullptr))
		{
			m_pitchControl = true;
			if (split != nullptr)
				m_pitchSplitAt = std::llround(frameAt(event));
			else
				m_pitchGlue = attribute(*glue, "direction");
		}
		else if (plain && alt && m_pitchHandle.empty())
		{
			m_pitchSplitAt = std::llround(frameAt(event));
		}
		m_drag = Drag::Pitch;
		m_pitchPressY = event.GetParameter<float>("mouse_y", 0.0F);
		m_pitchMoved = 0.0;
		renderPitch();
		return true;
	}

	// The starts of the segments selected, by start.
	std::vector<int64_t> SampleEditor::selectedPitchStarts() const
	{
		std::vector<int64_t> starts;
		for (const engine::ClipPitchSegment& segment : pitchSegments())
			if (m_pitchSelection.count(segment.start) != 0)
				starts.push_back(segment.start);
		return starts;
	}

	// A click on a segment selects it alone, unless it is one of several selected already (pp. 669-670).
	void SampleEditor::selectPitch(int64_t start)
	{
		if (m_pitchSelection.count(start) == 0)
			m_pitchSelection = {start};
	}

	// Splits the selected segment that spans the frame into two notes meeting there (p. 669).
	void SampleEditor::splitPitch(int64_t frame)
	{
		for (const engine::ClipPitchSegment& segment : pitchSegments())
			if (m_pitchSelection.count(segment.start) != 0 && frame > segment.start && frame < segment.end)
			{
				if (std::optional<Json> parameters = withPitchSelection({{"at", frame}}))
					m_binding.send("clip.splitPitchSegments", std::move(*parameters));
				return;
			}
	}

	// Glues the segments selected, or the one segment to the next one or, with direction previous, to the one before
	// (p. 670).
	void SampleEditor::gluePitch(int64_t start, const std::string& direction)
	{
		const std::vector<engine::ClipPitchSegment> segments = pitchSegments();
		std::vector<int64_t> starts = selectedPitchStarts();
		if (starts.size() != 1)
		{
			if (starts.size() > 1)
				m_binding.send("clip.gluePitchSegments", {{"clip", m_view.at("clip")}, {"segments", starts}});
			return;
		}
		const auto found = std::find_if(segments.begin(), segments.end(),
			[start](const engine::ClipPitchSegment& segment) { return segment.start == start; });
		if (found == segments.end())
			return;
		if (direction == "previous")
		{
			if (found == segments.begin())
				return;
			m_pitchSelection = {std::prev(found)->start};
		}
		else if (std::next(found) == segments.end())
		{
			return;
		}
		m_binding.send("clip.gluePitchSegments",
			{{"clip", m_view.at("clip")}, {"segments", Json::array({start})}, {"direction", direction}});
	}

	// Deletes the segments selected (p. 670).
	void SampleEditor::deletePitch()
	{
		const std::vector<int64_t> starts = selectedPitchStarts();
		if (!starts.empty())
			m_binding.send("clip.deletePitchSegments", {{"clip", m_view.at("clip")}, {"segments", starts}});
	}

	// The segment's smart controls (pp. 667-668): tilt or rotate a corner, the anchor and straighten range along the
	// upper edge, and warp or resize an end.
	void SampleEditor::movePitchHandle(const Rml::Event& event)
	{
		Rml::Element* display = m_root->QuerySelector(".se-display");
		if (display == nullptr || !(display->GetClientHeight() > 0.0F))
			return;
		if (m_pitchHandle == "resize")
		{
			resizePitch(event);
			return;
		}
		const std::vector<engine::ClipPitchSegment> segments =
			m_pitchHandle == "warp" ? clipPitchSegments() : pitchSegments();
		const auto found = std::find_if(segments.begin(), segments.end(),
			[this](const engine::ClipPitchSegment& segment) { return segment.start == m_pitchEdgeSegment; });
		if (m_pitchHandle == "warp")
		{
			const double frames = std::round(frameAt(event) - m_pitchHandleStart);
			const Json* item = clip();
			m_pitchHandleValue = found != segments.end() && item != nullptr
				? limitWarpFrames(segments, static_cast<size_t>(found - segments.begin()),
					  item->value("warp", Json::object()), m_length, m_pitchEdge, frames)
				: frames;
		}
		else if (m_pitchHandle == "tilt" || m_pitchHandle == "rotate")
		{
			const double up = m_pitchHandleStart - event.GetParameter<float>("mouse_y", 0.0F);
			m_pitchHandleValue = up / display->GetClientHeight() * (m_pitchHigh - m_pitchLow);
		}
		else if (found != segments.end())
		{
			const auto span = static_cast<double>(found->end - found->start);
			m_pitchHandleValue =
				span > 0.0 ? std::clamp((frameAt(event) - static_cast<double>(found->start)) / span, 0.0, 1.0) : 0.0;
		}
		renderPitch();
	}

	// The modifier keys change the snap mode of the drag (p. 674).
	void SampleEditor::movePitch(const Rml::Event& event)
	{
		if (!m_pitchHandle.empty())
		{
			if (!m_pitchHandleActive)
			{
				const bool vertical = m_pitchHandle == "tilt" || m_pitchHandle == "rotate";
				const double moved = vertical
					? std::abs(event.GetParameter<float>("mouse_y", 0.0F) - m_pitchHandleStart) / dpRatio()
					: std::abs(event.GetParameter<float>("mouse_x", 0.0F) - m_pitchHandlePressX) / dpRatio();
				if (moved < g_dragThreshold)
					return;
				m_pitchHandleActive = true;
				m_pitchClick.reset();
				m_pitchSplitAt.reset();
				m_pitchGlue.clear();
				m_pitchControl = false;
			}
			movePitchHandle(event);
			return;
		}
		Rml::Element* display = m_root->QuerySelector(".se-display");
		if (!(display->GetClientHeight() > 0.0F))
			return;
		m_pitchDragSnap = m_pitchSnap;
		if (modifier(event, "shift_key"))
			m_pitchDragSnap = "off";
		else if (modifier(event, "ctrl_key") || modifier(event, "meta_key"))
			m_pitchDragSnap = "absolute";
		else if (modifier(event, "alt_key"))
			m_pitchDragSnap = "relative";
		const double up = m_pitchPressY - event.GetParameter<float>("mouse_y", 0.0F);
		if (!m_pitchClick || std::abs(up) / dpRatio() >= g_dragThreshold)
		{
			m_pitchClick.reset();
			m_pitchMoved = up / display->GetClientHeight() * (m_pitchHigh - m_pitchLow);
		}
		renderPitch();
	}

	// Alt and a drag of a segment's start or end moves it, within the clip and its neighbours (p. 671).
	void SampleEditor::resizePitch(const Rml::Event& event)
	{
		const std::vector<engine::ClipPitchSegment> segments = pitchSegments();
		const auto found = std::find_if(segments.begin(), segments.end(),
			[this](const engine::ClipPitchSegment& segment) { return segment.start == m_pitchEdgeSegment; });
		if (found == segments.end())
			return;
		const auto index = static_cast<size_t>(found - segments.begin());
		const int64_t lower = index > 0 ? segments[index - 1].end : 0;
		const int64_t upper = index + 1 < segments.size() ? segments[index + 1].start : m_length;
		const double frame = frameAt(event);
		m_dragged = m_pitchEdge == "start"
			? std::clamp(frame, static_cast<double>(lower), static_cast<double>(found->end - 1))
			: std::clamp(frame, static_cast<double>(found->start + 1), static_cast<double>(upper));
		renderPitch();
	}

	// Up and Down move the selected segments by a semitone, with Shift by a cent; Left and Right select the one before
	// or after (pp. 666, 674); Backspace deletes them (p. 670).
	bool SampleEditor::pressPitchKey(const Rml::Event& event)
	{
		if (modifier(event, "ctrl_key") || modifier(event, "alt_key") || modifier(event, "meta_key"))
			return false;
		const auto key = event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN);
		if (key == Rml::Input::KI_BACK || key == Rml::Input::KI_DELETE)
		{
			if (m_pitchSelection.empty() || modifier(event, "shift_key"))
				return false;
			deletePitch();
			return true;
		}
		if (m_pitchSelection.empty())
			return false;
		if (key == Rml::Input::KI_UP || key == Rml::Input::KI_DOWN)
		{
			const double way = key == Rml::Input::KI_UP ? 1.0 : -1.0;
			const bool cent = modifier(event, "shift_key");
			const std::string snap = cent ? std::string("off") : m_pitchSnap;
			Json parameters = {{"semitones", cent ? way / 100.0 : way}, {"snap", snap}};
			bool byEvent = false;
			if (!cent && snapPitchEditing() && snap != "off")
			{
				const Json target = scaleTargetParameters();
				if (!target.empty())
				{
					parameters.update(target);
					parameters["next"] = true;
					byEvent = useChordTrack() && !useEditorScale();
				}
			}
			if (std::optional<Json> all = withPitchSelection(std::move(parameters), byEvent))
				m_binding.send("clip.movePitchSegments", std::move(*all));
			return true;
		}
		if (key != Rml::Input::KI_LEFT && key != Rml::Input::KI_RIGHT)
			return false;
		std::optional<int64_t> next;
		for (const engine::ClipPitchSegment& segment : pitchSegments())
			if (key == Rml::Input::KI_LEFT ? segment.start < *m_pitchSelection.begin()
										   : !next && segment.start > *m_pitchSelection.rbegin())
				next = segment.start;
		if (next)
			m_pitchSelection = {*next};
		renderPitch();
		return true;
	}

	// The segments over the waveform while Edit Pitch is on: each at the pitch it plays, with its note's name and
	// cents, and their pitch curves. The elements are rebuilt only when the segments' places change.
	void SampleEditor::renderPitch()
	{
		Rml::Element* root = m_root.get();
		renderScaleAssistant();
		Rml::Element* shown = root != nullptr ? root->QuerySelector(".se-pitch") : nullptr;
		if (shown == nullptr)
			return;
		setClass(root->QuerySelector(".sample-editor"), "edit-pitch", m_editPitch);
		setClass(root->QuerySelector("#se-edit-pitch"), "checked", m_editPitch);
		const Json* clipItem = clip();
		setClass(root->QuerySelector("#se-pitch-bypass"), "checked",
			clipItem != nullptr && clipItem->value("pitchBypass", false));
		Rml::ElementList items;
		root->QuerySelectorAll(items, "#se-pitch-snap-menu menuitem");
		for (Rml::Element* item : items)
		{
			const bool checked = attribute(*item, "pitch-snap") == m_pitchSnap;
			if (checked)
				setInner(root->QuerySelector("#se-pitch-snap"), item->GetInnerRML());
			if (checked && !item->HasAttribute("checked"))
				item->SetAttribute("checked", "");
			else if (!checked && item->HasAttribute("checked"))
				item->RemoveAttribute("checked");
		}
		const std::vector<engine::ClipPitchSegment> segments = pitchSegments();
		const std::optional<std::pair<int64_t, int64_t>> pending = m_pitchPendingStart;
		const auto selectedNow = [this, &pending](const engine::ClipPitchSegment& segment)
		{
			return m_pitchSelection.count(segment.start) != 0 ||
				(pending && segment.start == pending->first && m_pitchSelection.count(pending->second) != 0);
		};
		std::set<int64_t> selected;
		bool pendingFound = false;
		double lowest = 127.0;
		double highest = 0.0;
		std::optional<double> straighten; // the first segment's that a change would go to
		for (const engine::ClipPitchSegment& segment : segments)
		{
			if (m_editPitch && m_pitchSelection.count(segment.start) != 0)
				selected.insert(segment.start);
			if (pending && segment.start == pending->second)
				pendingFound = true;
			const double playedStart = engine::playedPitch(segment, static_cast<double>(segment.start));
			const double playedEnd = engine::playedPitch(segment, static_cast<double>(segment.end));
			lowest = std::min({lowest, segment.pitch, segment.pitch + segment.shift, playedStart, playedEnd});
			highest = std::max({highest, segment.pitch, segment.pitch + segment.shift, playedStart, playedEnd});
		}
		if (pendingFound)
			m_pitchPendingStart.reset();
		if (m_editPitch && pending && m_pitchSelection.count(pending->second) != 0)
			selected.insert(pending->second);
		if (!m_editPitch)
			m_pitchPendingStart.reset();
		m_pitchSelection = std::move(selected);
		std::optional<double> formant;
		std::optional<double> volume;
		bool any = false;
		bool allMuted = true;
		for (const engine::ClipPitchSegment& segment : segments)
			if (m_pitchSelection.empty() || selectedNow(segment))
			{
				if (!straighten)
					straighten = segment.straighten * 100.0;
				if (!formant)
					formant = segment.formant;
				if (!volume)
					volume = segment.volume;
				any = true;
				allMuted = allMuted && segment.muted;
			}
		setValue(root->QuerySelector("#se-pitch-straighten"), straighten.value_or(0.0));
		setValue(root->QuerySelector("#se-pitch-formant"), formant.value_or(0.0));
		setValue(root->QuerySelector("#se-pitch-volume"), volume.value_or(0.0));
		setClass(root->QuerySelector("#se-pitch-mute"), "checked", any && allMuted);
		askScaleSuggestions();
		if (!m_editPitch || segments.empty() || !(m_scale > 0.0))
		{
			setInner(shown, "");
			m_pitchRows.clear();
			return;
		}
		if (m_drag != Drag::Pitch)
		{
			// Three semitones of room around them, for their curves and for drags.
			m_pitchLow = std::floor(lowest) - 3.0;
			m_pitchHigh = std::ceil(highest) + 3.0;
			if (const double more = g_leastPitchRange - (m_pitchHigh - m_pitchLow); more > 0.0)
			{
				m_pitchLow -= std::floor(more / 2.0);
				m_pitchHigh += std::ceil(more / 2.0);
			}
		}
		std::string rml = R"(<curve class="se-pitch-curve"/><div class="se-pitch-guides"/>)";
		for (const engine::ClipPitchSegment& segment : segments)
			rml += R"(<div class="se-pitch-segment" segment=")" + std::to_string(segment.start) +
				R"("><span class="se-pitch-name text-small"/>)"
				R"(<div class="se-pitch-resize" edge="start"/><div class="se-pitch-resize" edge="end"/>)"
				R"(<div class="se-pitch-split"/>)"
				R"(<div class="se-pitch-glue" direction="previous"/><div class="se-pitch-glue" direction="next"/>)"
				R"(<div class="se-pitch-tilt" edge="start"/><div class="se-pitch-tilt" edge="end"/>)"
				R"(<div class="se-pitch-range" edge="start"/><div class="se-pitch-range" edge="end"/>)"
				R"(<div class="se-pitch-anchor"/></div>)";
		if (rml != m_pitchRows)
		{
			shown->SetInnerRML(rml);
			m_pitchRows = rml;
		}
		const double range = m_pitchHigh - m_pitchLow;
		if (Rml::Element* guides = shown->GetChild(1); guides != nullptr)
			renderPitchGuides(*guides, range);
		std::vector<CurvePoint> points;
		for (size_t i = 0; i < segments.size(); ++i)
		{
			const engine::ClipPitchSegment& segment = segments[i];
			Rml::Element* element = shown->GetChild(static_cast<int>(i) + 2);
			const bool chosen = selectedNow(segment);
			engine::ClipPitchSegment preview = segment;
			auto start = static_cast<double>(segment.start);
			auto end = static_cast<double>(segment.end);
			const bool handleDrag = chosen && m_drag == Drag::Pitch && !m_pitchHandle.empty();
			const bool resized = handleDrag && (m_pitchHandle == "resize" || m_pitchHandle == "warp") &&
				segment.start == m_pitchEdgeSegment;
			if (resized)
			{
				if (m_pitchHandle == "resize")
				{
					if (m_pitchEdge == "start")
						start = m_dragged;
					else
						end = m_dragged;
				}
				else if (m_pitchEdge == "start")
				{
					start = std::clamp(start + m_pitchHandleValue, 0.0, end - 1.0);
				}
				else
				{
					end = std::clamp(end + m_pitchHandleValue, start + 1.0, static_cast<double>(m_length));
				}
				preview.start = std::llround(start);
				preview.end = std::llround(end);
			}
			if (handleDrag && m_pitchHandle == "tilt")
			{
				if (m_pitchEdge == "start")
					preview.tiltStart = std::clamp(preview.tiltStart + m_pitchHandleValue, -24.0, 24.0);
				else
					preview.tiltEnd = std::clamp(preview.tiltEnd + m_pitchHandleValue, -24.0, 24.0);
			}
			else if (handleDrag && m_pitchHandle == "rotate")
			{
				const double anchor = std::clamp(preview.anchor, 0.0, 1.0);
				if (m_pitchEdge == "start" && anchor > 1e-9)
				{
					preview.tiltStart = std::clamp(preview.tiltStart + m_pitchHandleValue, -24.0, 24.0);
					preview.tiltEnd =
						std::clamp(preview.tiltEnd - (m_pitchHandleValue * (1.0 - anchor) / anchor), -24.0, 24.0);
				}
				else if (m_pitchEdge == "end" && anchor < 1.0 - 1e-9)
				{
					preview.tiltEnd = std::clamp(preview.tiltEnd + m_pitchHandleValue, -24.0, 24.0);
					preview.tiltStart =
						std::clamp(preview.tiltStart - (m_pitchHandleValue * anchor / (1.0 - anchor)), -24.0, 24.0);
				}
			}
			else if (handleDrag && m_pitchHandle == "anchor")
			{
				preview.anchor = m_pitchHandleValue;
			}
			else if (handleDrag && m_pitchHandle == "range")
			{
				if (m_pitchEdge == "start")
					preview.straightenFrom = std::clamp(m_pitchHandleValue, 0.0, preview.straightenTo);
				else
					preview.straightenTo = std::clamp(m_pitchHandleValue, preview.straightenFrom, 1.0);
			}
			const bool dragged = chosen && m_drag == Drag::Pitch && m_pitchMoved != 0.0;
			const bool previewed =
				handleDrag && m_pitchHandle != "resize" && m_pitchHandle != "warp" && m_pitchHandleValue != 0.0;
			double pitch = segment.pitch + segment.shift;
			if (dragged)
			{
				pitch = engine::movedPitch(pitch, m_pitchMoved, m_pitchDragSnap);
				const int64_t frame =
					std::clamp<int64_t>(segment.start, m_offset, std::max(m_offset, m_offset + m_eventLength - 1));
				pitch = snapToScale(pitch, frame, m_pitchDragSnap);
			}
			const double pitchDelta = pitch - (segment.pitch + segment.shift);
			setClass(element, "selected", chosen);
			setClass(element, "dragged",
				dragged || previewed ||
					(resized &&
						(start != static_cast<double>(segment.start) || end != static_cast<double>(segment.end))));
			setClass(element, "edited", engine::edited(preview));
			const double width = (end - start) / m_scale;
			setClass(element, "narrow", width < g_leastPitchNameWidth);
			element->SetProperty(Rml::PropertyId::Left, dp((start - m_start) / m_scale));
			element->SetProperty(Rml::PropertyId::Width, dp(width));
			element->SetProperty(Rml::PropertyId::Top, percent((m_pitchHigh - pitch - 0.5) / range * 100.0));
			element->SetProperty(Rml::PropertyId::Height, percent(100.0 / range));
			const int note = static_cast<int>(std::lround(pitch));
			const auto cents = std::lround((pitch - note) * 100.0);
			setInner(element->GetFirstChild(),
				engine::midi::pitchName(note) + (cents != 0 ? Rml::CreateString(" %+ld", cents) : ""));
			const auto place = [element](const char* selector, double fraction)
			{
				if (Rml::Element* handle = element->QuerySelector(selector))
					handle->SetProperty(Rml::PropertyId::Left, percent(std::clamp(fraction, 0.0, 1.0) * 100.0));
			};
			place(".se-pitch-range[edge=start]", preview.straightenFrom);
			place(".se-pitch-range[edge=end]", preview.straightenTo);
			place(".se-pitch-anchor", preview.anchor);
			const auto count = static_cast<double>(std::max<size_t>(1, segment.curve.size() - 1));
			for (size_t c = 0; c < segment.curve.size(); ++c)
			{
				CurvePoint point;
				point.position = start + ((end - start) * static_cast<double>(c) / count);
				const double played = engine::playedPitch(preview, point.position) + pitchDelta;
				point.value = std::clamp((played - m_pitchLow) / range, 0.0, 1.0);
				point.terminator = c + 1 == segment.curve.size();
				points.push_back(point);
			}
		}
		if (auto* curve = dynamic_cast<Curve*>(shown->GetFirstChild()))
		{
			curve->SetAttribute("start", m_start);
			curve->SetAttribute("scale", m_scale);
			curve->setVirginTerritory(true);
			curve->setPoints(std::move(points));
		}
	}

	bool SampleEditor::useEditorScale() const
	{
		return m_view.value("useEditorScale", false);
	}

	bool SampleEditor::useChordTrack() const
	{
		return m_view.value("useChordTrack", false);
	}

	bool SampleEditor::showScaleNoteGuides() const
	{
		return m_view.value("showScaleNoteGuides", false);
	}

	bool SampleEditor::snapPitchEditing() const
	{
		return m_view.value("snapPitchEditing", false);
	}

	bool SampleEditor::scaleAssistantActive() const
	{
		return useEditorScale() || useChordTrack();
	}

	int SampleEditor::scaleRoot() const
	{
		if (m_view.contains("scale") && m_view.at("scale").is_object())
			return m_view.at("scale").value("root", 0);
		return 0;
	}

	std::string SampleEditor::scaleType() const
	{
		if (m_view.contains("scale") && m_view.at("scale").is_object())
			return m_view.at("scale").value("type", std::string("major"));
		return "major";
	}

	std::string SampleEditor::chordTrackMode() const
	{
		return m_view.value("chordTrackMode", std::string("chordsAndScales"));
	}

	Json SampleEditor::scaleTargetParameters() const
	{
		if (useEditorScale())
			return {{"scale", {{"root", scaleRoot()}, {"type", scaleType()}}}};
		if (useChordTrack())
			return {{"chordTrackMode", chordTrackMode()}};
		return Json::object();
	}

	std::vector<int> SampleEditor::scaleNotesAt(int64_t frame) const
	{
		const auto guides = m_view.find("scaleGuides");
		if (guides == m_view.end() || !guides->is_array())
			return {};
		for (const Json& span : *guides)
		{
			const auto start = span.at("start").get<int64_t>();
			const auto end = span.at("end").get<int64_t>();
			if (frame < start || frame >= end)
				continue;
			std::vector<int> notes;
			for (const Json& note : span.at("notes"))
				notes.push_back(note.get<int>());
			return notes;
		}
		return {};
	}

	double SampleEditor::snapToScale(double pitch, int64_t frame, const std::string& snapMode) const
	{
		if (snapMode == "off" || !snapPitchEditing() || !scaleAssistantActive())
			return pitch;
		const std::vector<int> notes = scaleNotesAt(frame);
		if (notes.empty())
			return pitch;
		return engine::snappedPitch(pitch, notes, snapMode == "relative");
	}

	// The Scale Assistant (reference manual pp. 661, 671-673, 677-679): its section in the inspector, the scale
	// suggestions its pop-up menu offers, the guides over the display and the pitches Snap Pitch Editing allows.
	void SampleEditor::renderScaleAssistant()
	{
		Rml::Element* root = m_root.get();
		if (root == nullptr)
			return;
		setClass(root->QuerySelector("#se-scale-use-editor"), "checked", useEditorScale());
		setClass(root->QuerySelector("#se-scale-use-chord"), "checked", useChordTrack());
		setClass(root->QuerySelector("#se-scale-guides"), "checked", showScaleNoteGuides());
		setClass(root->QuerySelector("#se-scale-snap"), "checked", snapPitchEditing());
		const int rootNote = std::clamp(scaleRoot(), 0, 11);
		const std::string type = scaleType();
		setInner(root->QuerySelector("#se-scale-root"),
			Rml::StringUtilities::EncodeRml(m_strings.text(g_noteIds[static_cast<size_t>(rootNote)])));
		setInner(root->QuerySelector("#se-scale-type"),
			Rml::StringUtilities::EncodeRml(m_strings.text(scaleTypeLabelId(type))));
		setInner(root->QuerySelector("#se-scale-chord-mode"),
			Rml::StringUtilities::EncodeRml(m_strings.text(chordTrackModeLabelId(chordTrackMode()))));
		const auto checkItems = [root](const char* selector, const char* name, const std::string& value)
		{
			Rml::ElementList items;
			root->QuerySelectorAll(items, selector);
			for (Rml::Element* item : items)
			{
				const bool checked = attribute(*item, name) == value;
				if (checked && !item->HasAttribute("checked"))
					item->SetAttribute("checked", "");
				else if (!checked && item->HasAttribute("checked"))
					item->RemoveAttribute("checked");
			}
		};
		checkItems("#se-scale-root-menu menuitem", "scale-root", std::to_string(rootNote));
		checkItems("#se-scale-type-menu menuitem", "scale-type", type);
		checkItems("#se-scale-chord-mode-menu menuitem", "chord-track-mode", chordTrackMode());
		Rml::Element* suggestions = root->QuerySelector("#se-scale-suggestions");
		const auto count = static_cast<uint64_t>(m_scaleSuggestions.size());
		if (suggestions != nullptr)
		{
			setInner(suggestions,
				Rml::StringUtilities::EncodeRml(
					m_strings.text("sampleEditor.scaleSuggestions", {{"count", std::to_string(count)}})));
			if (count > 0)
				suggestions->RemoveAttribute("disabled");
			else
				suggestions->SetAttribute("disabled", "");
		}
		std::string rows;
		for (const Json& each : m_scaleSuggestions)
		{
			const int suggestionRoot = std::clamp(each.value("root", 0), 0, 11);
			const std::string suggestionType = each.value("type", std::string("major"));
			const std::string label = m_strings.text(g_noteIds[static_cast<size_t>(suggestionRoot)]) + " " +
				m_strings.text(scaleTypeLabelId(suggestionType));
			rows += std::string(R"(<menuitem scale-suggestion-root=")") + std::to_string(suggestionRoot) +
				R"(" scale-suggestion-type=")" + suggestionType + R"(">)" + Rml::StringUtilities::EncodeRml(label) +
				"</menuitem>";
		}
		Rml::Element* menu = root->QuerySelector("#se-scale-suggestions-menu");
		if (menu != nullptr && rows != m_scaleSuggestionRows)
		{
			menu->SetInnerRML(rows);
			m_scaleSuggestionRows = rows;
		}
		if (Rml::Element* quantize = root->QuerySelector("#se-scale-quantize"); quantize != nullptr)
		{
			if (scaleAssistantActive() && !pitchSegments().empty())
				quantize->RemoveAttribute("disabled");
			else
				quantize->SetAttribute("disabled", "");
		}
	}

	// Asks the engine for the scales that fit the selected segments, or all that the event shows, when they change.
	void SampleEditor::askScaleSuggestions()
	{
		if (!hasEvent())
		{
			if (!m_scaleSuggestions.empty() || !m_scaleSuggestionKey.empty())
			{
				m_scaleSuggestions = Json::array();
				m_scaleSuggestionKey.clear();
				m_scaleSuggestionRows.clear();
				renderScaleAssistant();
			}
			return;
		}
		const std::vector<engine::ClipPitchSegment> segments = pitchSegments();
		std::vector<int64_t> starts;
		if (m_editPitch && !m_pitchSelection.empty())
			for (const engine::ClipPitchSegment& segment : segments)
				if (m_pitchSelection.count(segment.start) != 0)
					starts.push_back(segment.start);
		std::string key = std::to_string(m_event) + "|";
		for (const int64_t start : starts)
			key += std::to_string(start) + ",";
		key += "|";
		for (const engine::ClipPitchSegment& segment : segments)
			key += std::to_string(segment.start) + ":" + std::to_string(segment.end) + ":" +
				Rml::CreateString("%.4f", segment.pitch + segment.shift) + ",";
		if (key == m_scaleSuggestionKey)
			return;
		m_scaleSuggestionKey = key;
		if (segments.empty())
		{
			m_scaleSuggestions = Json::array();
			m_scaleSuggestionRows.clear();
			renderScaleAssistant();
			return;
		}
		Json parameters = {{"event", m_event}};
		if (!starts.empty())
			parameters["segments"] = starts;
		m_binding.send("scaleAssistant.suggestions", parameters,
			[this, alive = std::weak_ptr<bool>(m_alive), event = m_event, key](const engine::Result& result)
			{
				if (alive.expired() || m_event != event || m_scaleSuggestionKey != key)
					return;
				m_scaleSuggestions = result.ok() ? result.value.value("suggestions", Json::array()) : Json::array();
				renderScaleAssistant();
			});
	}

	// The Scale Assistant's guides over the display: darker bands on the pitches the active scale or chord track
	// does not allow (reference manual pp. 661, 671-673).
	void SampleEditor::renderPitchGuides(Rml::Element& guides, double range)
	{
		if (!showScaleNoteGuides() || !scaleAssistantActive() || !hasEvent() || !(m_scale > 0.0) || !(range > 0.0))
		{
			if (guides.GetNumChildren() > 0)
				guides.SetInnerRML("");
			return;
		}
		struct Band
		{
			double from = 0.0;
			double to = 0.0;
			int note = 0;
		};
		std::vector<Band> bands;
		const double width = displayWidth() > 0.0 ? displayWidth() * m_scale : static_cast<double>(m_length);
		const double visibleFrom = std::max(m_start, static_cast<double>(m_offset));
		const double visibleTo = std::min(m_start + width, static_cast<double>(m_offset + m_eventLength));
		const auto listed = m_view.find("scaleGuides");
		if (listed != m_view.end() && listed->is_array())
			for (const Json& span : *listed)
			{
				const double from = std::max(span.at("start").get<double>(), visibleFrom);
				const double to = std::min(span.at("end").get<double>(), visibleTo);
				if (!(to > from))
					continue;
				std::vector<int> notes;
				for (const Json& note : span.at("notes"))
					notes.push_back(note.get<int>());
				for (int note = static_cast<int>(std::floor(m_pitchLow));
					note <= static_cast<int>(std::ceil(m_pitchHigh)); ++note)
				{
					if (note + 0.5 <= m_pitchLow || note - 0.5 >= m_pitchHigh)
						continue;
					const int pitchClass = ((note % 12) + 12) % 12;
					if (std::find(notes.begin(), notes.end(), pitchClass) != notes.end())
						continue;
					bands.push_back({from, to, note});
				}
			}
		if (static_cast<size_t>(guides.GetNumChildren()) != bands.size())
		{
			std::string rml;
			for (size_t i = 0; i < bands.size(); ++i)
				rml += R"(<div class="se-outside se-pitch-guide"/>)";
			guides.SetInnerRML(rml);
		}
		for (size_t i = 0; i < bands.size(); ++i)
		{
			Rml::Element* band = guides.GetChild(static_cast<int>(i));
			if (band == nullptr)
				continue;
			const double top = std::min(m_pitchHigh, bands[i].note + 0.5);
			const double bottom = std::max(m_pitchLow, bands[i].note - 0.5);
			band->SetProperty(Rml::PropertyId::Left, dp((bands[i].from - m_start) / m_scale));
			band->SetProperty(Rml::PropertyId::Width, dp((bands[i].to - bands[i].from) / m_scale));
			band->SetProperty(Rml::PropertyId::Top, percent((m_pitchHigh - top) / range * 100.0));
			band->SetProperty(Rml::PropertyId::Height, percent((top - bottom) / range * 100.0));
		}
	}

	// The hitpoints that count, and the disabled ones (pp. 636-640): a line each, with its handle at the top,
	// .locked and .disabled. The elements are rebuilt only when they change.
	void SampleEditor::renderHitpoints()
	{
		Rml::Element* shown = m_root ? m_root->QuerySelector(".se-hitpoints") : nullptr;
		if (shown == nullptr)
			return;
		const Json* item = hasEvent() && m_scale > 0.0 ? clip() : nullptr;
		std::string rml;
		if (item != nullptr)
			for (const Json& hitpoint : item->value("hitpoints", Json::array()))
			{
				const bool locked = hitpoint.at("locked").get<bool>();
				const bool disabled = hitpoint.at("disabled").get<bool>();
				if (hitpoint.at("active").get<bool>() || disabled)
					rml += std::string(R"(<div class="se-hitpoint)") + (locked ? " locked" : "") +
						(disabled ? " disabled" : "") + R"(" hitpoint=")" +
						std::to_string(hitpoint.at("position").get<int64_t>()) +
						R"("><div class="se-hitpoint-line"/><div class="se-hitpoint-handle"/></div>)";
			}
		if (rml != m_hitpointRows)
		{
			shown->SetInnerRML(rml);
			m_hitpointRows = rml;
		}
		for (int i = 0; i < shown->GetNumChildren(); ++i)
		{
			Rml::Element* hitpoint = shown->GetChild(i);
			const auto position = std::stoll(attribute(*hitpoint, "hitpoint"));
			const double frame =
				m_drag == Drag::Hitpoint && position == m_hitpoint ? m_dragged : static_cast<double>(position);
			hitpoint->SetProperty(Rml::PropertyId::Left, dp((frame - m_start) / m_scale));
		}
	}

	// The regions list (p. 624): a row per region of the clip with its name, start and end, the selected one
	// .selected. The rows are built again only when other regions are listed, or in another order: a changed name,
	// start or end changes the row's cells. So a double click's second press lands on the row its first one
	// selected, also when the first press took what was typed in another row: RmlUi sends dblclick only then.
	void SampleEditor::renderRegions()
	{
		Rml::Element* list = m_root ? m_root->QuerySelector(".se-region-list") : nullptr;
		if (list == nullptr)
			return;
		std::string rml;
		std::vector<std::array<std::string, 4>> rows; // id, name, start and end, as the cells show them
		for (const Json& clip : m_project.value("clips", Json::array()))
			if (hasEvent() && clip.at("id") == m_view.at("clip"))
				for (const Json& each : clip.value("regions", Json::array()))
				{
					rows.push_back({std::to_string(each.at("id").get<uint64_t>()),
						Rml::StringUtilities::EncodeRml(each.at("name").get<std::string>()),
						std::to_string(each.at("start").get<int64_t>()),
						std::to_string(each.at("end").get<int64_t>())});
					const auto& [id, name, start, end] = rows.back();
					rml.append(R"(<div class="se-region" region=")")
						.append(id)
						.append(R"("><span class="se-region-name" field="name" data-i18n-user="">)")
						.append(name)
						.append(R"(</span><span class="se-region-start" field="start">)")
						.append(start)
						.append(R"(</span><span class="se-region-end" field="end">)")
						.append(end)
						.append("</span></div>");
				}
		if (rml != m_regionRows)
		{
			// The regions changed meanwhile, such as by an undo: what is being typed goes, before its field does,
			// whose blur would otherwise take it.
			finishEditing(false);
			bool same = static_cast<size_t>(list->GetNumChildren()) == rows.size();
			for (size_t i = 0; same && i < rows.size(); ++i)
				same = attribute(*list->GetChild(static_cast<int>(i)), "region") == rows[i][0];
			if (same)
				for (size_t i = 0; i < rows.size(); ++i)
				{
					Rml::Element* row = list->GetChild(static_cast<int>(i));
					const std::array<const char*, 3> cells{"[field=name]", "[field=start]", "[field=end]"};
					for (size_t c = 0; c < cells.size(); ++c)
						if (Rml::Element* cell = row->QuerySelector(cells[c]); cell != nullptr)
							cell->SetInnerRML(rows[i][c + 1]);
				}
			else
				list->SetInnerRML(rml);
			m_regionRows = rml;
		}
		if (!m_editing)
		{
			// The field of the last edit, hidden since; not from its own events, which this never runs in.
			m_editedRegion = 0;
			Rml::ElementList fields;
			list->QuerySelectorAll(fields, ".se-region-field");
			for (Rml::Element* field : fields)
				field->GetParentNode()->RemoveChild(field);
		}
		for (int i = 0; i < list->GetNumChildren(); ++i)
		{
			Rml::Element* row = list->GetChild(i);
			setClass(row, "selected", attribute(*row, "region") == std::to_string(m_region));
		}
	}

	// Asks media.peaks for the display's columns, or the overview's of the whole clip; one question of each in
	// flight, and what changed meanwhile is asked once it is answered.
	void SampleEditor::ask(bool overview)
	{
		const auto index = static_cast<size_t>(overview);
		Rml::Element* wave = m_root ? m_root->QuerySelector(overview ? ".se-overview-wave" : ".se-wave") : nullptr;
		if (wave == nullptr || !hasEvent() || !(m_scale > 0.0))
			return;
		if (m_asking[index])
		{
			m_again[index] = true;
			return;
		}
		const double width = wave->GetClientWidth() / dpRatio();
		double from = 0.0;
		auto to = static_cast<double>(m_length);
		if (!overview)
		{
			from = std::max(0.0, std::floor(m_start));
			to = std::min(to, std::ceil(m_start + (width * m_scale)));
		}
		int channels = 1;
		for (const Json& media : m_project.value("media", Json::array()))
			if (media.at("id") == m_media)
				channels = std::max(media.at("channels").get<int>(), 1);
		const auto frames = static_cast<int64_t>(to - from);
		const int64_t pixels = std::clamp<int64_t>(
			std::llround(width * dpRatio() * (to - from) / std::max(to - from, overview ? to : width * m_scale)), 1,
			std::min(g_maxPixels, g_maxColumnValues / channels));
		if (frames < 1 || !(width > 0.0))
			return;
		m_asking[index] = true;
		m_binding.send("media.peaks",
			{{"media", m_media}, {"start", static_cast<int64_t>(from)}, {"frames", frames}, {"pixels", pixels}},
			[this, alive = std::weak_ptr<bool>(m_alive), overview, index, from, to](const engine::Result& result)
			{
				if (alive.expired())
					return;
				m_asking[index] = false;
				Rml::Element* shown =
					m_root ? m_root->QuerySelector(overview ? ".se-overview-wave" : ".se-wave") : nullptr;
				if (auto* waveform = dynamic_cast<Waveform*>(shown); waveform != nullptr && result.ok())
				{
					std::vector<PeakColumns> columns;
					for (const Json& channel : result.value.at("channels"))
						columns.push_back({channel.at("min").get<std::vector<int16_t>>(),
							channel.at("max").get<std::vector<int16_t>>()});
					waveform->setPeaks({from, to - from}, std::move(columns));
				}
				if (std::exchange(m_again[index], false))
					ask(overview);
			});
	}

	void SampleEditor::ProcessEvent(Rml::Event& event)
	{
		if (event.GetType() == g_dialogCloseEvent && m_question && event.GetCurrentElement() == m_question.get())
		{
			m_question->RemoveEventListener(g_dialogCloseEvent, this);
			m_question.reset();
			const auto answer = event.GetParameter<Rml::String>("result", "cancel");
			if (answer == "newVersion" || answer == "all")
			{
				m_processParameters["sharedCopies"] = answer;
				sendProcess(m_processParameters);
			}
			else
			{
				m_drawSamples.clear();
			}
			render();
			return;
		}
		Rml::Element* target = event.GetTargetElement();
		if (target == nullptr || !m_root)
			return;
		switch (event.GetId())
		{
		case Rml::EventId::Resize:
			if (hasEvent() && m_fitted != m_event)
			{
				show();
			}
			else
			{
				render();
				ask(false);
				ask(true);
			}
			break;
		case Rml::EventId::Click:
			click(*target);
			break;
		case Rml::EventId::Dblclick:
			// A double click on a region's name, start or end types a new one (p. 625).
			if (Rml::Element* cell = withAttribute(target, "field", m_root.get());
				cell != nullptr && cell->GetParentNode() != nullptr && cell->GetParentNode()->HasAttribute("region"))
				editRegion(*cell);
			break;
		case Rml::EventId::Keydown:
		case Rml::EventId::Keyup:
			// Modifier keys going down and up anywhere in the window change the pointer while the mouse rests (#1857).
			// The document hears them; the root hears key downs before its fields do.
			if (Rml::Context* context = m_root.get()->GetContext(); context != nullptr)
				if (Rml::Element* hovered = context->GetHoverElement())
					showPointer(heldModifiers(event), *hovered);
			if (event.GetId() == Rml::EventId::Keyup || event.GetCurrentElement() != m_root.get())
				break;
			if (event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN) == Rml::Input::KI_ESCAPE)
				m_draggedRegion = nullptr;
			// Tab plays the next slice while Edit Hitpoints is on (p. 640), in place of moving the focus, except in a
			// text field.
			if (event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN) == Rml::Input::KI_TAB &&
				m_editHitpoints && !modifier(event, "shift_key") && !modifier(event, "ctrl_key") &&
				!modifier(event, "alt_key") && !modifier(event, "meta_key") && target->GetTagName() != "input" &&
				target->GetTagName() != "textarea" && target->GetTagName() != "select")
			{
				playNextSlice();
				event.StopPropagation();
				break;
			}
			if (m_editPitch && withClass(target, "se-display", m_root.get()) != nullptr && pressPitchKey(event))
			{
				event.StopPropagation(); // not a key command
				break;
			}
			if (m_editing && target == m_editing.get())
			{
				const auto key = event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN);
				if (key == Rml::Input::KI_RETURN || key == Rml::Input::KI_NUMPADENTER || key == Rml::Input::KI_ESCAPE)
				{
					finishEditing(key != Rml::Input::KI_ESCAPE);
					event.StopPropagation(); // not a key command
				}
			}
			break;
		case Rml::EventId::Blur:
			if (m_editing && target == m_editing.get())
				finishEditing(true);
			break;
		case Rml::EventId::Mousedown:
			press(event, *target);
			break;
		case Rml::EventId::Mousescroll:
			wheel(event);
			break;
		case Rml::EventId::Dragstart:
			m_draggedRegion = nullptr;
			if (const Rml::Element* row = withAttribute(target, "region", m_root.get()))
				if (const Json* selected = region(std::stoull(attribute(*row, "region"))))
				{
					m_draggedRegion = *selected;
					m_draggedRegion["clip"] = m_view.at("clip");
				}
			break;
		case Rml::EventId::Dragend:
			if (!m_draggedRegion.is_null() && m_regionDrop && m_view.at("clip") == m_draggedRegion.at("clip"))
				if (const Json* selected = region(m_draggedRegion.at("id").get<uint64_t>()); selected != nullptr &&
					selected->at("start") == m_draggedRegion.at("start") &&
					selected->at("end") == m_draggedRegion.at("end"))
					m_regionDrop(m_draggedRegion, event.GetParameter<float>("mouse_x", 0.0F),
						event.GetParameter<float>("mouse_y", 0.0F));
			m_draggedRegion = nullptr;
			break;
		case Rml::EventId::Mousemove:
			showPointer(heldModifiers(event), *target);
			move(event);
			break;
		case Rml::EventId::Mouseup:
			release(event);
			break;
		case Rml::EventId::Change:
			changed(event, *target);
			break;
		default:
			break;
		}
	}

	void SampleEditor::click(Rml::Element& target)
	{
		Rml::Element* root = m_root.get();
		if (target.GetId() == "se-half-axis")
		{
			m_halfAxis = !m_halfAxis;
			renderAxes();
			return;
		}
		if (const Rml::Element* item = withAttribute(&target, "zoom", root))
		{
			zoomAction(attribute(*item, "zoom"));
			return;
		}
		if (const Rml::Element* item = withAttribute(&target, "level-unit", root))
		{
			m_levelDb = attribute(*item, "level-unit") == "db";
			renderAxes();
			return;
		}
		if (const Rml::Element* item = withAttribute(&target, "process", root))
		{
			process(attribute(*item, "process"));
			return;
		}
		if (const Rml::Element* item = withAttribute(&target, "beats", root))
		{
			if (hasEvent())
				m_binding.send(
					"clip.setHitpointFilter", {{"clip", m_view.at("clip")}, {"beats", attribute(*item, "beats")}});
			return;
		}
		if (const Rml::Element* button = withAttribute(&target, "se-tool", root))
		{
			for (const auto& [tool, name] : g_tools)
				if (attribute(*button, "se-tool") == name)
					setTool(tool);
			return;
		}
		if (Rml::Element* button = withAttribute(&target, "layout", root))
		{
			const bool shown = !button->IsClassSet("checked");
			setClass(button, "checked", shown);
			setClass(root->QuerySelector(".sample-editor"), ("no-" + attribute(*button, "layout")).c_str(), !shown);
			return;
		}
		if (const Rml::Element* row = withAttribute(&target, "region", root))
		{
			// A click on a region shows it in the display (p. 625).
			m_region = std::stoull(attribute(*row, "region"));
			render();
			if (const Json* shown = region(m_region))
				reveal(shown->at("start").get<double>(), shown->at("end").get<double>());
			return;
		}
		const Rml::Element* named = withAttribute(&target, "id", root);
		const std::string id = named != nullptr ? attribute(*named, "id") : std::string();
		if (clickWarp(id) || clickPitch(target, id))
			return;
		if (id == "se-snap")
		{
			m_binding.send("snap.set", {{"on", !snapSettings().on}});
			return;
		}
		if (id == "se-show-grid")
		{
			m_showGrid = !m_showGrid;
			render();
			return;
		}
		if (const Rml::Element* item = withAttribute(&target, "grid-type", root))
		{
			const engine::SnapSettings snap = snapSettings();
			m_binding.send(
				"snap.set", {{"grid", attribute(*item, "grid-type")}, {"format", engine::gridFormatName(snap.format)}});
			return;
		}
		if (id == "se-zero-crossing")
		{
			const bool on = m_project.contains("snap") && m_project.at("snap").value("zeroCrossing", false);
			m_binding.send("snap.set", {{"zeroCrossing", !on}});
			return;
		}
		if (id == "se-auto-scroll")
		{
			m_autoScroll = !m_autoScroll;
			setClass(root->QuerySelector("#se-auto-scroll"), "checked", m_autoScroll);
			moveCursor(m_cursor);
			return;
		}
		if (id == "se-audition-loop")
		{
			m_auditionLoop = !m_auditionLoop;
			renderAudition();
			return;
		}
		if (!hasEvent())
			return;
		if (id == "se-audition")
		{
			audition();
			return;
		}
		if (clickHitpoints(target, id))
			return;
		const auto [start, end] = rangeOrEvent();
		if (const Rml::Element* button = withAttribute(&target, "select", root))
		{
			m_binding.send("sampleEditor.set", {{"select", attribute(*button, "select")}});
			return;
		}
		if (id == "se-set-locators")
		{
			m_binding.send("transport.set",
				{{"left", projectSample(static_cast<double>(start))},
					{"right", projectSample(static_cast<double>(end))}});
			return;
		}
		if (id == "se-locate")
		{
			// To the start, and from there to the end (p. 619).
			const int64_t first = std::max<int64_t>(0, projectSample(static_cast<double>(start)));
			const int64_t last = std::max<int64_t>(0, projectSample(static_cast<double>(end)));
			m_binding.send("transport.get", Json::object(),
				[this, alive = std::weak_ptr<bool>(m_alive), first, last](const engine::Result& result)
				{
					if (!alive.expired() && result.ok())
						m_binding.send("transport.locate",
							{{"position", result.value.at("position").get<int64_t>() == first ? last : first}});
				});
			return;
		}
		if (id == "se-loop")
		{
			// Loop Selection: the locators around it, and cycle playback from its start (p. 619).
			const int64_t left = std::max<int64_t>(0, projectSample(static_cast<double>(start)));
			const int64_t right = std::max<int64_t>(left, projectSample(static_cast<double>(end)));
			m_binding.send("transport.set", {{"left", left}, {"right", right}, {"cycle", true}});
			m_binding.send("transport.locate", {{"position", left}});
			m_binding.send("transport.play");
			return;
		}
		if (id == "se-create-sampler")
		{
			// From the selection range, or the whole event without one (reference manual p. 711).
			m_binding.send("sampler.create", {{"event", m_view.at("event")}, {"start", start}, {"end", end}});
			return;
		}
		if (id == "se-add-region" || id == "se-range-region")
		{
			m_binding.send("clip.addRegion", {{"clip", m_view.at("clip")}, {"start", start}, {"end", end}},
				[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (!alive.expired() && result.ok())
					{
						m_region = result.value.at("region").at("id").get<uint64_t>();
						render();
					}
				});
			return;
		}
		const Json* selected = region(m_region);
		if (selected == nullptr)
			return;
		if (id == "se-remove-region")
		{
			m_binding.send("clip.removeRegion", {{"clip", m_view.at("clip")}, {"region", m_region}});
		}
		else if (id == "se-play-region")
		{
			auditionClip(selected->at("start").get<int64_t>(), selected->at("end").get<int64_t>());
		}
		else if (id == "se-select-region")
		{
			// Selects the region and zooms to it (p. 624).
			m_binding.send(
				"sampleEditor.set", {{"selectionStart", selected->at("start")}, {"selectionEnd", selected->at("end")}});
			fit(selected->at("start").get<double>(), selected->at("end").get<double>());
		}
	}

	// A field in the regions list in place of a region's name, start or end, with what it shows selected, so that
	// typing replaces it. The cell hides while the field shows; finishEditing hides the field, and the next
	// renderRegions removes it.
	void SampleEditor::editRegion(Rml::Element& cell)
	{
		finishEditing(true);
		Rml::Element* row = cell.GetParentNode();
		const std::string field = attribute(cell, "field");
		Rml::XMLAttributes attributes;
		attributes["type"] = "text";
		attributes["class"] = "se-region-field se-region-" + field;
		Rml::Element* input =
			row->InsertBefore(Rml::Factory::InstanceElement(row, "input", "input", attributes), cell.GetNextSibling());
		if (input == nullptr)
			return;
		m_editing = input->GetObserverPtr();
		m_editedRegion = std::stoull(attribute(*row, "region"));
		m_editedField = field;
		m_edited = Rml::StringUtilities::DecodeRml(cell.GetInnerRML());
		input->SetAttribute("value", m_edited);
		setClass(&cell, "off", true);
		input->Focus();
		if (auto* text = dynamic_cast<Rml::ElementFormControlInput*>(input))
			text->Select();
	}

	void SampleEditor::finishEditing(bool keep)
	{
		Rml::Element* field = m_editing.get();
		m_editing.reset();
		if (field == nullptr)
			return;
		const auto typed = field->GetAttribute<Rml::String>("value", m_edited);
		setClass(field, "off", true);
		if (const Rml::Element* row = field->GetParentNode())
			for (int i = 0; i < row->GetNumChildren(); ++i)
				if (row->GetChild(i)->HasAttribute("field"))
					setClass(row->GetChild(i), "off", false);
		if (keep && typed != m_edited && hasEvent())
		{
			Json parameters = {{"clip", m_view.at("clip")}, {"region", m_editedRegion}};
			if (m_editedField == "name" && !typed.empty())
				parameters["name"] = typed;
			else if (const std::optional<int64_t> frame = integer(typed);
				frame && m_editedField != "name" && frame != integer(m_edited))
				parameters[m_editedField] = *frame; // not 0100 for 100: no undo step that changes nothing
			if (parameters.size() > 2)
				m_binding.send("clip.setRegion", parameters); // the engine refuses what isn't a section of the clip
		}
		if (m_root)
			m_root->GetOwnerDocument()->Focus(); // keys are key commands again
		requestView();                           // whose answer renders the list without the field
	}

	// The Hitpoints section's buttons (pp. 637-647). Edit Hitpoints detects the hitpoints of a clip that has none.
	bool SampleEditor::clickHitpoints(Rml::Element& target, const std::string& id)
	{
		Rml::Element* root = m_root.get();
		Rml::Element* options = root->QuerySelector(".se-midi-options");
		if (id == "se-edit-hitpoints")
		{
			m_editHitpoints = !m_editHitpoints;
			m_editPitch = m_editPitch && !m_editHitpoints;
			m_sliceEnd = 0; // Tab starts at the first slice
			const Json* item = clip();
			if (m_editHitpoints && item != nullptr && item->value("hitpoints", Json::array()).empty())
				m_binding.send("clip.detectHitpoints", {{"clip", m_view.at("clip")}});
			render();
			return true;
		}
		if (id == "se-remove-hitpoints")
		{
			m_binding.send("clip.removeHitpoints", {{"clip", m_view.at("clip")}});
			return true;
		}
		if (const Rml::Element* button = withAttribute(&target, "create", root))
		{
			// MIDI Notes asks for its options first (Convert Hitpoints to MIDI Notes, pp. 646-647).
			const std::string create = attribute(*button, "create");
			if (create == "midiNotes")
				setClass(options, "off", false);
			else
				sendFromHitpoints({{"event", m_event}, {"create", create}});
			return true;
		}
		for (const char* option : {"velocity-mode", "destination"})
			if (const Rml::Element* button = withAttribute(&target, option, root))
			{
				Rml::ElementList choices;
				root->QuerySelectorAll(choices, std::string(".se-") + option);
				for (Rml::Element* choice : choices)
					setClass(choice, "checked", choice == button);
				return true;
			}
		if (id != "se-midi-ok" && id != "se-midi-cancel")
			return false;
		setClass(options, "off", true);
		if (id == "se-midi-ok")
		{
			const auto number = [root](const char* selector)
			{
				const Rml::Element* field = root->QuerySelector(selector);
				return field != nullptr ? field->GetAttribute<double>("value", 0.0) : 0.0;
			};
			const Rml::Element* mode = root->QuerySelector(".se-velocity-mode.checked");
			Json parameters = {{"event", m_event}, {"create", "midiNotes"},
				{"velocityMode", mode != nullptr ? attribute(*mode, "velocity-mode") : "dynamic"},
				{"velocity", number("#se-midi-velocity") / 127.0}, {"pitch", std::lround(number("#se-midi-pitch"))},
				{"length", std::llround(number("#se-midi-length")) * (time::g_ticksPerQuarter / 4)}};
			// First Selected Track (p. 647): the first MIDI or instrument track selected in the project window.
			if (root->QuerySelector(".se-destination[destination=track].checked") != nullptr)
			{
				const uint64_t track = firstSelectedMidiTrack();
				if (track == 0)
				{
					setInner(root->QuerySelector("#se-process-message"),
						Rml::StringUtilities::EncodeRml(m_strings.text("sampleEditor.selectMidiTrackFirst")));
					return true;
				}
				parameters["track"] = track;
			}
			// Project Clipboard (p. 647): the part goes to the range clipboard, for pasting.
			if (root->QuerySelector(".se-destination[destination=clipboard].checked") != nullptr)
				parameters["clipboard"] = true;
			sendFromHitpoints(parameters);
		}
		return true;
	}

	void SampleEditor::sendFromHitpoints(const Json& parameters)
	{
		setInner(m_root->QuerySelector("#se-process-message"), "");
		m_binding.send("event.fromHitpoints", parameters,
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && !result.ok() && m_root)
					setInner(
						m_root->QuerySelector("#se-process-message"), Rml::StringUtilities::EncodeRml(result.error));
			});
	}

	uint64_t SampleEditor::firstSelectedMidiTrack() const
	{
		if (!m_selectedTracks || !m_project.contains("tracks"))
			return 0;
		for (const uint64_t id : m_selectedTracks())
			for (const Json& track : m_project.at("tracks"))
				if (track.at("id") == id && (track.at("type") == "midi" || track.at("type") == "instrument"))
					return id;
		return 0;
	}

	// A filter's slider moved: one undo step for each drag (clip.setHitpointFilter), the minimum length from
	// milliseconds.
	void SampleEditor::changed(Rml::Event& event, Rml::Element& target)
	{
		const std::string id = attribute(target, "id");
		if (id == "se-audition-volume") // decibels, 0 at the top
		{
			m_auditionLevel = std::pow(10.0, event.GetParameter<float>("value", 0.0F) / 20.0);
			return;
		}
		if (hasEvent() && (id == "se-scroll" || id == "se-horizontal-zoom" || id == "se-vertical-zoom"))
		{
			const double value = event.GetParameter<float>("value", 0.0F);
			const int gesture = event.GetParameter<int>("gesture", 0);
			const bool remember = gesture == 0 || gesture != m_zoomGesture;
			m_zoomGesture = gesture;
			if (id == "se-vertical-zoom")
			{
				setZoom({m_start, m_scale, std::exp2(-value)}, remember);
			}
			else
			{
				const double width = std::max(1.0, displayWidth());
				const double full = std::max(g_minScale, static_cast<double>(m_length) / width);
				const double scale = id == "se-horizontal-zoom" ? full * std::pow(g_minScale / full, value) : m_scale;
				const double room = std::max(0.0, static_cast<double>(m_length) - (width * scale));
				setZoom({id == "se-scroll" ? room * value : std::min(m_start, room), scale, m_gain}, remember);
			}
			return;
		}
		if (hasEvent() && id == "se-audio-tempo")
		{
			m_binding.send(
				"clip.setWarp", {{"clip", m_view.at("clip")}, {"tempo", event.GetParameter<float>("value", 120.0F)}});
			return;
		}
		if (hasEvent() && id == "se-pitch-straighten")
		{
			if (const std::optional<Json> parameters =
					withPitchSelection({{"amount", event.GetParameter<float>("value", 0.0F)}}))
				m_binding.sendStep(event.GetParameter<int>("gesture", 0), "straighten pitch",
					m_strings.text("undo.straightenPitch"),
					Json::array({{{"command", "clip.straightenPitchSegments"}, {"parameters", *parameters}}}));
			return;
		}
		if (hasEvent() && (id == "se-pitch-formant" || id == "se-pitch-volume"))
		{
			const bool formant = id == "se-pitch-formant";
			if (const std::optional<Json> parameters =
					withPitchSelection({{formant ? "percent" : "volume", event.GetParameter<float>("value", 0.0F)}}))
				m_binding.sendStep(event.GetParameter<int>("gesture", 0), formant ? "shift formant" : "pitch volume",
					m_strings.text(formant ? "undo.shiftFormant" : "undo.setPitchVolume"),
					Json::array({{{"command", formant ? "clip.setPitchSegmentFormant" : "clip.setPitchSegmentVolume"},
						{"parameters", *parameters}}}));
			return;
		}
		if (!hasEvent() ||
			(id != "se-threshold" && id != "se-intensity" && id != "se-minimum-length" && id != "se-beats-tolerance"))
			return;
		const double value = event.GetParameter<float>("value", 0.0F);
		Json parameters = {{"clip", m_view.at("clip")}};
		if (id == "se-threshold")
			parameters["threshold"] = value;
		else if (id == "se-intensity")
			parameters["intensity"] = value;
		else if (id == "se-minimum-length")
			parameters["minimumLength"] = std::llround(value * sampleRate() / 1000.0);
		else
			parameters["beatsTolerance"] = value;
		m_binding.sendStep(event.GetParameter<int>("gesture", 0), "hitpoint filter " + id,
			m_strings.text("undo.filterHitpoints"),
			Json::array({{{"command", "clip.setHitpointFilter"}, {"parameters", parameters}}}));
	}

	// Edit Hitpoints' gestures in the display (pp. 636, 639-640): a click on a hitpoint's handle locks or unlocks
	// it; on its line, with Shift it disables or enables it, with Ctrl and Alt it resets it, and a drag moves it; Alt
	// and a click elsewhere inserts one, and a click between two plays that slice.
	void SampleEditor::pressHitpoint(Rml::Event& event, Rml::Element& target, double frame)
	{
		const Rml::Element* root = m_root.get();
		const Json clipId = m_view.at("clip");
		if (const Rml::Element* hitpoint = withClass(&target, "se-hitpoint", root))
		{
			const auto position = std::stoll(attribute(*hitpoint, "hitpoint"));
			const Json at = {{"clip", clipId}, {"position", position}};
			Json parameters = at;
			if (withClass(&target, "se-hitpoint-handle", root) != nullptr)
				parameters["locked"] = !hitpoint->IsClassSet("locked");
			else if (modifier(event, "shift_key"))
				parameters["disabled"] = !hitpoint->IsClassSet("disabled");
			else if ((modifier(event, "ctrl_key") || modifier(event, "meta_key")) && modifier(event, "alt_key"))
				parameters.update({{"locked", false}, {"disabled", false}});
			if (parameters != at)
			{
				m_binding.send("clip.setHitpoint", parameters);
				return;
			}
			m_drag = Drag::Hitpoint;
			m_hitpoint = position;
			m_dragged = static_cast<double>(position);
			return;
		}
		if (modifier(event, "alt_key"))
		{
			m_binding.send("clip.addHitpoint", {{"clip", clipId}, {"position", std::llround(frame)}});
			return;
		}
		playSlice(frame);
	}

	// Play back Slice: the clip from the hitpoint that counts before the frame to the one after, or the event's
	// start and end, as the play tool plays it. A click plays all of it (p. 639).
	void SampleEditor::playSlice(double frame)
	{
		auto from = static_cast<double>(m_offset);
		auto to = static_cast<double>(m_offset + m_eventLength);
		if (const Json* item = clip())
			for (const Json& hitpoint : item->value("hitpoints", Json::array()))
			{
				const auto position = hitpoint.at("position").get<double>();
				if (!hitpoint.at("active").get<bool>())
					continue;
				if (position <= frame && position > from)
					from = position;
				else if (position > frame && position < to)
					to = position;
			}
		const int64_t start = std::llround(from);
		const int64_t end = std::llround(to);
		if (end <= start)
			return;
		m_sliceEnd = end;
		auditionClip(start, end);
	}

	void SampleEditor::playNextSlice()
	{
		if (hasEvent() && m_editHitpoints && m_sliceEnd < m_offset + m_eventLength)
			playSlice(static_cast<double>(std::max(m_sliceEnd, m_offset)));
	}

	// Scrubs the clip, and moves the project cursor to where the frame plays, as scrubbing locates (p. 634).
	void SampleEditor::scrub(double frame)
	{
		m_binding.send("audition.scrub", {{"clip", m_view.at("clip")}, {"position", std::llround(frame)}});
		m_binding.send("transport.locate", {{"position", std::max<int64_t>(0, projectSample(frame))}});
	}

	void SampleEditor::press(Rml::Event& event, Rml::Element& target)
	{
		if (!hasEvent() || event.GetParameter<int>("button", 0) != 0)
			return;
		const Rml::Element* root = m_root.get();
		if (withClass(&target, "se-overview", root) != nullptr)
		{
			// A click in the overview shows that part of the clip (p. 615), and a drag moves it.
			m_drag = Drag::Overview;
			move(event);
			return;
		}
		if (withClass(&target, "se-display", root) == nullptr)
			return;
		const double frame = frameAt(event);
		m_pressed = m_dragged = frame;
		if (const Rml::Element* handle = withClass(&target, "se-region-handle", root))
		{
			m_regionEdge = attribute(*handle, "edge");
			m_drag = Drag::Region;
			return;
		}
		// The snap point can be dragged with any tool (p. 628).
		if (withClass(&target, "se-snap-point", root) != nullptr)
		{
			m_drag = Drag::SnapPoint;
			return;
		}
		if (m_editHitpoints)
		{
			pressHitpoint(event, target, frame);
			return;
		}
		if (m_freeWarp)
		{
			pressWarp(event, target);
			return;
		}
		if (m_editPitch && pressPitch(event, target))
			return;
		switch (m_tool)
		{
		case SampleTool::Draw:
			if (m_scale / dpRatio() > 1.0)
			{
				if (frame >= static_cast<double>(m_offset) && frame <= static_cast<double>(m_offset + m_eventLength))
					pressVolume(event);
			}
			else if (m_scale / dpRatio() <= 1.0 && !m_processPending && m_processJob == 0 && !m_question)
			{
				m_drawSamples.clear();
				m_drag = Drag::Draw;
				drawSamples(event);
			}
			break;
		case SampleTool::Range:
			// Shift and a click moves the nearer end of the selection range (p. 635).
			if (event.GetParameter<int>("shift_key", 0) != 0 && m_selectionStart < m_selectionEnd)
				m_pressed = std::abs(frame - static_cast<double>(m_selectionStart)) <
						std::abs(frame - static_cast<double>(m_selectionEnd))
					? static_cast<double>(m_selectionEnd)
					: static_cast<double>(m_selectionStart);
			else
				m_pressed = m_dragged = snapFrame(frame);
			m_drag = Drag::Range;
			render();
			break;
		case SampleTool::Zoom:
			// Zooms in, with Alt out (p. 630).
			zoom(event.GetParameter<int>("alt_key", 0) != 0 ? 1.0 / g_zoomStep : g_zoomStep, frame);
			break;
		case SampleTool::Play:
			// The clip, also outside the event (p. 630).
			m_drag = Drag::Play;
			auditionClip(std::llround(frame), std::nullopt);
			break;
		case SampleTool::Scrub:
			m_drag = Drag::Scrub;
			scrub(frame);
			break;
		}
	}

	const Json* SampleEditor::audioEvent() const
	{
		if (m_project.contains("audioEvents"))
			for (const Json& event : m_project.at("audioEvents"))
				if (event.at("id") == m_event)
					return &event;
		return nullptr;
	}

	void SampleEditor::pressVolume(const Rml::Event& event)
	{
		const Json* source = audioEvent();
		if (source == nullptr || m_processPending || m_processJob != 0 || m_question)
			return;
		auto* display = m_root->QuerySelector(".se-display");
		if (display->GetClientHeight() <= 0.0F)
			return;
		m_curveBefore = source->at("volumeCurve");
		m_curveGain = engine::volumeGain(source->value("volume", 0.0));
		m_curvePressY = event.GetParameter<float>("mouse_y", 0.0F);
		const double fraction =
			std::clamp(1.0 - ((m_curvePressY - display->GetAbsoluteTop()) / display->GetClientHeight()), 0.0, 1.0);
		m_curveSeed = {{"position", std::llround(m_pressed)},
			{"volume", engine::volumeDb(fraction * g_volumeLineTop / m_curveGain)}, {"curve", 0.0}};
		m_curvePoint.reset();
		m_curveFreehand = modifier(event, "ctrl_key") || modifier(event, "meta_key");
		m_curveDrawn.clear();
		double nearest = 6.0;
		if (!m_curveFreehand)
			for (size_t i = 0; i < m_curveBefore.size(); ++i)
			{
				const Json& point = m_curveBefore[i];
				const double at = point.at("position").get<double>();
				const double level = std::clamp(
					m_curveGain * engine::volumeGain(point.at("volume").get<double>()) / g_volumeLineTop, 0.0, 1.0);
				const double y = display->GetAbsoluteTop() + ((1.0 - level) * display->GetClientHeight());
				const double distance =
					std::max(std::abs(at - m_pressed) / m_scale, std::abs(y - m_curvePressY) / dpRatio());
				if (at >= static_cast<double>(m_offset) && at <= static_cast<double>(m_offset + m_eventLength) &&
					distance <= nearest)
				{
					nearest = distance;
					m_curvePoint = i;
					m_curveSeed = point;
				}
			}
		m_drag = Drag::VolumeCurve;
		moveVolume(event);
	}

	void SampleEditor::moveVolume(const Rml::Event& event, bool release)
	{
		auto* display = m_root->QuerySelector(".se-display");
		if (display->GetClientHeight() <= 0.0F)
			return;
		const double y = event.GetParameter<float>("mouse_y", 0.0F);
		const auto frame = std::clamp<int64_t>(std::llround(frameAt(event)), m_offset, m_offset + m_eventLength);
		if (m_curveFreehand && !m_curveDrawn.empty() && !release &&
			static_cast<double>(std::abs(frame - m_drawLast)) / m_scale < 4.0)
			return;
		m_curvePoints = m_curveBefore;
		if (m_curveFreehand)
		{
			const double fraction =
				std::clamp(1.0 - ((y - display->GetAbsoluteTop()) / display->GetClientHeight()), 0.0, 1.0);
			if (!m_curveDrawn.empty())
			{
				for (auto point = m_curveDrawn.lower_bound(std::min(frame, m_drawLast));
					point != m_curveDrawn.end() && point->first <= std::max(frame, m_drawLast);)
					if (point->first != m_drawLast)
						point = m_curveDrawn.erase(point);
					else
						++point;
			}
			m_curveDrawn[frame] = engine::volumeDb(fraction * g_volumeLineTop / m_curveGain);
			m_drawLast = frame;
			m_curvePoints.erase(std::remove_if(m_curvePoints.begin(), m_curvePoints.end(),
									[&](const Json& point)
									{
										return point.at("position") >= m_curveDrawn.begin()->first &&
											point.at("position") <= m_curveDrawn.rbegin()->first;
									}),
				m_curvePoints.end());
			for (const auto& [position, volume] : m_curveDrawn)
				m_curvePoints.push_back({{"position", position}, {"volume", volume}, {"curve", 0.0}});
		}
		else
		{
			Json point = m_curveSeed;
			point["position"] =
				std::clamp<int64_t>(std::llround(m_curveSeed.at("position").get<double>() + frameAt(event) - m_pressed),
					m_offset, m_offset + m_eventLength);
			const double from =
				m_curveGain * engine::volumeGain(m_curveSeed.at("volume").get<double>()) / g_volumeLineTop;
			const double fraction =
				std::clamp(from - ((y - m_curvePressY) / display->GetClientHeight()), 0.0, std::max(from, 1.0));
			if (fraction != from)
				point["volume"] = engine::volumeDb(fraction * g_volumeLineTop / m_curveGain);
			if (m_curvePoint)
				m_curvePoints[*m_curvePoint] = std::move(point);
			else
				m_curvePoints.push_back(std::move(point));
		}
		std::stable_sort(m_curvePoints.begin(), m_curvePoints.end(),
			[](const Json& a, const Json& b) { return a.at("position") < b.at("position"); });
		renderVolume();
	}

	void SampleEditor::renderVolume()
	{
		auto* display = m_root ? m_root->QuerySelector(".se-display") : nullptr;
		if (display == nullptr)
			return;
		auto* lines = dynamic_cast<FadeLines*>(display->QuerySelector(".se-volume-curve"));
		if (lines == nullptr)
		{
			lines = dynamic_cast<FadeLines*>(
				display->AppendChild(display->GetOwnerDocument()->CreateElement("fade-lines")));
			if (lines == nullptr)
				return;
			lines->SetClass("se-volume-curve", true);
		}
		const Json* source = audioEvent();
		FadeLines::Lane lane;
		lane.height = display->GetClientHeight() / dpRatio();
		if (hasEvent() && source != nullptr)
		{
			VolumeLine volume;
			volume.start = static_cast<double>(m_offset);
			volume.end = static_cast<double>(m_offset + m_eventLength);
			volume.offset = m_offset;
			volume.rate = 1.0;
			volume.gain = engine::volumeGain(source->value("volume", 0.0));
			volume.points = engine::gainPoints(
				engine::volumeCurveFromJson(m_drag == Drag::VolumeCurve ? m_curvePoints : source->at("volumeCurve")));
			volume.handles = true;
			lane.volumes.push_back(std::move(volume));
		}
		lines->SetAttribute("start", m_start);
		lines->SetAttribute("scale", m_scale);
		lines->setLanes({std::move(lane)});
	}

	void SampleEditor::drawSamples(const Rml::Event& event)
	{
		auto* wave = dynamic_cast<Waveform*>(m_root->QuerySelector(".se-wave"));
		if (wave == nullptr || wave->channels().empty() || wave->GetClientHeight() <= 0.0F)
			return;
		const double height = wave->GetClientHeight() / static_cast<double>(wave->channels().size());
		const double y = event.GetParameter<float>("mouse_y", 0.0F) - wave->GetAbsoluteTop();
		if (m_drawSamples.empty())
			m_drawChannel =
				static_cast<int>(std::clamp(y / height, 0.0, static_cast<double>(wave->channels().size() - 1)));
		const auto frame = std::clamp<int64_t>(std::llround(frameAt(event)), 0, m_length - 1);
		const auto value =
			static_cast<float>(std::clamp((1.0 - (2.0 * ((y / height) - m_drawChannel))) / m_gain, -1.0, 1.0));
		if (m_drawSamples.empty())
		{
			m_drawSamples[frame] = value;
		}
		else
		{
			const int64_t first = std::min(frame, m_drawSamples.begin()->first);
			const int64_t last = std::max(frame, m_drawSamples.rbegin()->first);
			if (last - first >= 65536)
				return;
			const float previous = m_drawSamples.at(m_drawLast);
			for (int64_t at = std::min(frame, m_drawLast); at <= std::max(frame, m_drawLast); ++at)
			{
				const double fraction = frame == m_drawLast
					? 1.0
					: static_cast<double>(at - m_drawLast) / static_cast<double>(frame - m_drawLast);
				m_drawSamples[at] = static_cast<float>(previous + ((value - previous) * fraction));
			}
		}
		m_drawLast = frame;
		renderDraw();
	}

	void SampleEditor::renderDraw()
	{
		Rml::Element* display = m_root ? m_root->QuerySelector(".se-display") : nullptr;
		if (display == nullptr)
			return;
		auto* curve = dynamic_cast<Curve*>(display->QuerySelector(".se-draw-stroke"));
		const auto* wave = dynamic_cast<Waveform*>(display->QuerySelector(".se-wave"));
		if (!hasEvent() || m_drawSamples.empty() || wave == nullptr || wave->channels().empty())
		{
			if (curve != nullptr)
				display->RemoveChild(curve);
			return;
		}
		if (curve == nullptr)
		{
			curve = dynamic_cast<Curve*>(display->AppendChild(display->GetOwnerDocument()->CreateElement("curve")));
			if (curve == nullptr)
				return;
			curve->SetClass("se-draw-stroke", true);
			curve->setVirginTerritory(true);
		}
		const auto channels = static_cast<double>(wave->channels().size());
		curve->SetProperty(Rml::PropertyId::Top, percent(100.0 * m_drawChannel / channels));
		curve->SetProperty(Rml::PropertyId::Height, percent(100.0 / channels));
		curve->SetAttribute("start", m_start);
		curve->SetAttribute("scale", m_scale);
		std::vector<CurvePoint> points;
		points.reserve(m_drawSamples.size());
		for (const auto& [frame, value] : m_drawSamples)
			points.push_back({static_cast<double>(frame), std::clamp(0.5 + (0.5 * value * m_gain), 0.0, 1.0)});
		curve->setPoints(std::move(points), m_drawSamples.size() == 1);
	}

	void SampleEditor::move(Rml::Event& event)
	{
		if (m_drag == Drag::None || !hasEvent() || !m_root)
			return;
		if (m_drag == Drag::Overview)
		{
			Rml::Element* overview = m_root->QuerySelector(".se-overview");
			const double width = overview != nullptr ? overview->GetClientWidth() : 0.0;
			if (!(width > 0.0))
				return;
			const double x = event.GetParameter<float>("mouse_x", 0.0F) - overview->GetAbsoluteLeft();
			const double visible = displayWidth() * m_scale;
			const double centre = std::clamp(x / width, 0.0, 1.0) * static_cast<double>(m_length);
			m_start = std::clamp(centre - (visible / 2.0), 0.0, std::max(0.0, static_cast<double>(m_length) - visible));
			render();
			ask(false);
			return;
		}
		if (m_drag == Drag::Pitch)
		{
			movePitch(event);
			return;
		}
		m_dragged = draggedFrame(event, m_drag);
		if (m_drag == Drag::Draw)
		{
			drawSamples(event);
		}
		else if (m_drag == Drag::VolumeCurve)
		{
			moveVolume(event);
		}
		else if (m_drag == Drag::Scrub)
		{
			scrub(m_dragged);
		}
		else
		{
			render(); // the range, the snap point or a hitpoint dragged
		}
	}

	void SampleEditor::release(Rml::Event& event)
	{
		if (m_drag == Drag::VolumeCurve)
			moveVolume(event, true);
		else if (m_drag == Drag::Pitch)
			movePitch(event);
		const Drag drag = std::exchange(m_drag, Drag::None);
		if (drag == Drag::None || !hasEvent() || !m_root)
			return;
		if (drag == Drag::Play || drag == Drag::Scrub)
		{
			m_binding.send("audition.stop");
			return;
		}
		if (drag == Drag::Overview)
			return;
		if (drag == Drag::Pitch)
		{
			if (!m_pitchHandle.empty() && std::exchange(m_pitchHandleActive, false))
			{
				const std::string handle = std::exchange(m_pitchHandle, std::string());
				const std::string edge = std::exchange(m_pitchEdge, std::string());
				const int64_t start = std::exchange(m_pitchEdgeSegment, int64_t{0});
				const double value = std::exchange(m_pitchHandleValue, 0.0);
				if (handle == "resize")
				{
					const auto to = std::llround(std::exchange(m_dragged, 0.0));
					for (const engine::ClipPitchSegment& segment : pitchSegments())
						if (segment.start == start && to != (edge == "start" ? segment.start : segment.end))
						{
							if (edge == "start")
							{
								if (m_pitchSelection.erase(start) != 0)
									m_pitchSelection.insert(to);
								m_pitchPendingStart = std::pair<int64_t, int64_t>{start, to};
							}
							m_binding.send("clip.resizePitchSegments",
								{{"clip", m_view.at("clip")}, {"segments", Json::array({start})}, {edge, to}},
								[this, alive = std::weak_ptr<bool>(m_alive), to](const engine::Result& result)
								{
									if (alive.expired() || result.ok() || !m_pitchPendingStart ||
										m_pitchPendingStart->second != to)
										return;
									m_pitchSelection.erase(to);
									m_pitchPendingStart.reset();
									renderPitch();
								});
							break;
						}
				}
				else if (handle == "warp")
				{
					if (const auto frames = std::llround(value); frames != 0)
					{
						setInner(m_root->QuerySelector("#se-process-message"), "");
						m_binding.send("clip.warpPitchSegments",
							{{"clip", m_view.at("clip")}, {"segments", Json::array({start})}, {"edge", edge},
								{"frames", frames}},
							[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
							{
								if (!alive.expired() && !result.ok() && m_root)
									setInner(m_root->QuerySelector("#se-process-message"),
										Rml::StringUtilities::EncodeRml(result.error));
							});
					}
				}
				else if (handle == "tilt")
				{
					if (value != 0.0)
						sendPitch("clip.tiltPitchSegments", {{"edge", edge}, {"semitones", value}});
				}
				else if (handle == "rotate")
				{
					if (value != 0.0)
						sendPitch("clip.rotatePitchSegments", {{"edge", edge}, {"semitones", value}});
				}
				else if (handle == "anchor")
				{
					const std::vector<engine::ClipPitchSegment> segments = pitchSegments();
					const bool changes = std::any_of(segments.begin(), segments.end(),
						[&](const engine::ClipPitchSegment& segment)
						{
							return (m_pitchSelection.empty() || m_pitchSelection.count(segment.start) != 0) &&
								segment.anchor != value;
						});
					if (changes)
						sendPitch("clip.setPitchSegmentAnchor", {{"anchor", value}});
				}
				else if (handle == "range")
				{
					Json commands = Json::array();
					for (const engine::ClipPitchSegment& segment : pitchSegments())
					{
						if (!m_pitchSelection.empty() && m_pitchSelection.count(segment.start) == 0)
							continue;
						const double from =
							edge == "start" ? std::clamp(value, 0.0, segment.straightenTo) : segment.straightenFrom;
						const double to =
							edge == "end" ? std::clamp(value, segment.straightenFrom, 1.0) : segment.straightenTo;
						if (from == segment.straightenFrom && to == segment.straightenTo)
							continue;
						commands.push_back({{"command", "clip.straightenPitchSegments"},
							{"parameters",
								{{"clip", m_view.at("clip")}, {"segments", Json::array({segment.start})},
									{"amount", segment.straighten * 100.0}, {"from", from}, {"to", to}}}});
					}
					if (!commands.empty())
						m_binding.sendStep(
							0, "straighten pitch", m_strings.text("undo.straightenPitch"), std::move(commands));
				}
				renderPitch();
				return;
			}
			m_pitchHandle.clear();
			m_pitchEdge.clear();
			m_pitchHandlePressX = 0.0;
			m_pitchHandleValue = 0.0;
			m_pitchHandleStart = 0.0;
			std::optional<std::set<int64_t>> clicked = std::exchange(m_pitchClick, std::nullopt);
			const std::optional<int64_t> splitAt = std::exchange(m_pitchSplitAt, std::nullopt);
			const std::string glue = std::exchange(m_pitchGlue, std::string());
			const bool control = std::exchange(m_pitchControl, false);
			if (clicked)
			{
				const int64_t start = clicked->empty() ? 0 : *clicked->begin();
				const bool keep =
					control && !clicked->empty() && m_pitchSelection.size() > 1 && m_pitchSelection.count(start) != 0;
				if (!keep)
					m_pitchSelection = std::move(*clicked);
				if (splitAt)
					splitPitch(*splitAt);
				else if (!glue.empty())
					gluePitch(start, glue);
			}
			const double moved = std::exchange(m_pitchMoved, 0.0);
			const std::vector<engine::ClipPitchSegment> segments = pitchSegments();
			Json parameters = {{"semitones", moved}, {"snap", m_pitchDragSnap}};
			bool byEvent = false;
			if (snapPitchEditing() && m_pitchDragSnap != "off")
			{
				const Json target = scaleTargetParameters();
				if (!target.empty())
				{
					parameters.update(target);
					byEvent = useChordTrack() && !useEditorScale();
				}
			}
			const auto moves = [&](const engine::ClipPitchSegment& segment)
			{
				const double pitch = segment.pitch + segment.shift;
				if (m_pitchSelection.count(segment.start) == 0)
					return false;
				double targetPitch = engine::movedPitch(pitch, moved, m_pitchDragSnap);
				const int64_t frame =
					std::clamp<int64_t>(segment.start, m_offset, std::max(m_offset, m_offset + m_eventLength - 1));
				targetPitch = snapToScale(targetPitch, frame, m_pitchDragSnap);
				return targetPitch != pitch;
			};
			if (moved != 0.0 && std::any_of(segments.begin(), segments.end(), moves))
				if (std::optional<Json> all = withPitchSelection(std::move(parameters), byEvent))
					m_binding.send("clip.movePitchSegments", std::move(*all));
			renderPitch();
			return;
		}
		if (drag == Drag::VolumeCurve)
		{
			if (m_curvePoints != m_curveBefore)
				m_binding.send("audioEvent.setVolumeCurve", {{"event", m_event}, {"points", m_curvePoints}});
			return;
		}
		if (drag == Drag::Draw)
		{
			drawSamples(event);
			Json samples = Json::array();
			for (const auto& [frame, value] : m_drawSamples)
				samples.push_back(value);
			if (!samples.empty())
				sendProcess({{"event", m_event}, {"operation", "draw"}, {"start", m_drawSamples.begin()->first},
					{"end", m_drawSamples.rbegin()->first + 1}, {"channel", m_drawChannel}, {"samples", samples}});
			return;
		}
		const double mouse = frameAt(event); // where the mouse is, before the grid
		m_dragged = draggedFrame(event, drag);
		if (drag == Drag::Region)
		{
			if (const Json* selected = region(m_region);
				selected != nullptr && std::abs(mouse - m_pressed) / m_scale >= g_dragThreshold)
			{
				const int64_t frame = std::clamp<int64_t>(std::llround(m_dragged),
					m_regionEdge == "start" ? 0 : selected->at("start").get<int64_t>() + 1,
					m_regionEdge == "end" ? m_length : selected->at("end").get<int64_t>() - 1);
				if (frame != selected->at(m_regionEdge).get<int64_t>())
					m_binding.send(
						"clip.setRegion", {{"clip", m_view.at("clip")}, {"region", m_region}, {m_regionEdge, frame}});
			}
			render();
			return;
		}
		if (drag == Drag::Hitpoint)
		{
			// A press without a drag leaves it where it is; moved, it is locked (p. 640).
			const double moved = std::abs(m_dragged - static_cast<double>(m_hitpoint)) / m_scale;
			const auto to = std::clamp<int64_t>(std::llround(m_dragged), 0, m_length - 1);
			if (moved >= g_dragThreshold && to != m_hitpoint)
				m_binding.send(
					"clip.setHitpoint", {{"clip", m_view.at("clip")}, {"position", m_hitpoint}, {"moveTo", to}});
			render();
			return;
		}
		if (drag == Drag::WarpMarker)
		{
			// A press without a drag changes nothing.
			const auto to = std::clamp<int64_t>(std::llround(m_dragged), 1, m_length - 1);
			if (std::abs(m_dragged - m_pressed) / m_scale >= g_dragThreshold)
			{
				if (m_marker < 0)
					m_binding.send("clip.addWarpMarker",
						{{"clip", m_view.at("clip")}, {"position", std::llround(m_pressed)}, {"target", to}});
				else
					m_binding.send(
						"clip.setWarpMarker", {{"clip", m_view.at("clip")}, {"position", m_marker}, {"target", to}});
			}
			render();
			return;
		}
		if (drag == Drag::SnapPoint)
		{
			// Within the event: a snap point outside it counts as none.
			const double frame =
				std::clamp(m_dragged, static_cast<double>(m_offset), static_cast<double>(m_offset + m_eventLength - 1));
			// A press without a drag leaves it where it is, not on the grid.
			if (std::abs(mouse - m_pressed) / m_scale >= g_dragThreshold || !snapSettings().on)
				m_binding.send("event.setSnapPoint", {{"events", {m_event}}, {"position", projectSample(frame)}});
			render();
			return;
		}
		const auto from = std::llround(std::min(m_pressed, m_dragged));
		const auto to = std::llround(std::max(m_pressed, m_dragged));
		const bool zeroCrossing = m_project.contains("snap") && m_project.at("snap").value("zeroCrossing", false);
		// A click without a drag selects nothing.
		m_binding.send("sampleEditor.set",
			{{"selectionStart", from == to ? 0 : from}, {"selectionEnd", from == to ? 0 : to},
				{"zeroCrossing", zeroCrossing}});
		render();
	}
}
