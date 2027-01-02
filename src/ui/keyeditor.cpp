// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/keyeditor.h"

#include "engine/document/document.h"
#include "engine/document/serialize.h"
#include "engine/midi/articulationmaps.h"
#include "engine/midi/chords.h"
#include "engine/midi/controllerlanes.h"
#include "engine/midi/functions.h"
#include "engine/midi/harmony.h"
#include "engine/midi/quantizesettings.h"
#include "engine/time/tempomap.h"
#include "platform/log.h"
#include "ui/articulationnames.h"
#include "ui/controllerlanes.h"
#include "ui/cursors.h"
#include "ui/docking.h"
#include "ui/editorruler.h"
#include "ui/localization.h"
#include "ui/markers.h"
#include "ui/mixer.h"
#include "ui/partborders.h"
#include "ui/stringtable.h"
#include "ui/timeformat.h"
#include "ui/timelinezoom.h"
#include "ui/toolbox.h"
#include "ui/trackloop.h"
#include "ui/wheel.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/ComputedValues.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <exception>
#include <filesystem>
#include <limits>
#include <map>
#include <set>
#include <tuple>
#include <utility>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		constexpr int g_pitches = 128;
		constexpr double g_maxVelocity = 127.0;
		constexpr float g_edge = 6.0F; // dp at a note's ends where the object selection tool resizes it
		// dp on the expression editor's borders that grab a smart control, and at its corners and middle (p. 1310).
		constexpr float g_expressionEdge = 6.0F;
		constexpr float g_expressionCorner = 12.0F;
		constexpr std::array<Rml::EventId, 10> g_rootEvents = {Rml::EventId::Mousedown, Rml::EventId::Mousemove,
			Rml::EventId::Mouseover, Rml::EventId::Mouseup, Rml::EventId::Mousescroll, Rml::EventId::Drag,
			Rml::EventId::Dragend, Rml::EventId::Click, Rml::EventId::Dblclick, Rml::EventId::Change};
		// dp the drumstick goes from its press before its release deletes the sound's later notes too (p. 1242)
		constexpr float g_dragThreshold = 4.0F;
		// The zoom the keyboard's left part drags (p. 1261): its limits, and the dp a drag goes to the right to double
		// it.
		constexpr float g_minPitchZoom = 0.25F;
		constexpr float g_maxPitchZoom = 4.0F;
		constexpr float g_zoomDoubling = 100.0F;
		constexpr float g_zoomSnap = 0.05F; // within 5 dp of a drag of zoom 1, in doublings, the zoom is 1 (#1627)
		// dp: the drum editor's Adapt to Zoom (p. 1227) snaps to the finest note value at least this wide
		constexpr double g_minGridWidth = 12.0;
		// The horizontal zoom (#679, reference manual p. 101): the note display shows at least a sixteenth note, and
		// the wheel scrolls a tenth of what it shows per line.
		constexpr int64_t g_minView = time::g_ticksPerQuarter / 4;
		constexpr double g_wheelScroll = 0.1;

		constexpr std::array<std::pair<KeyTool, const char*>, 11> g_tools = {{
			{KeyTool::ObjectSelection, "objectSelection"},
			{KeyTool::RangeSelection, "rangeSelection"},
			{KeyTool::Draw, "draw"},
			{KeyTool::Line, "line"},
			{KeyTool::Erase, "erase"},
			{KeyTool::Trim, "trim"},
			{KeyTool::Split, "split"},
			{KeyTool::Glue, "glue"},
			{KeyTool::Mute, "mute"},
			{KeyTool::Zoom, "zoom"},
			{KeyTool::TimeWarp, "timeWarp"},
		}};
		constexpr std::array<const char*, 11> g_toolTitleIds = {"toolbar.objectSelection", "toolbar.rangeSelection",
			"toolbar.draw", "toolbar.line", "toolbar.erase", "keyEditorMenu.trim", "toolbar.split", "toolbar.glue",
			"toolbar.mute", "toolbar.zoom", "toolbar.timeWarp"};
		// The tools' icons (resources/icons), as the project window's toolbar shows them. The drum editor's draw
		// button keeps its Drumstick label instead: there is no icon for it.
		constexpr std::array<const char*, 11> g_toolIcons = {"tool-pointer", "tool-range", "tool-draw", "tool-line",
			"tool-erase", "tool-trim", "tool-split", "tool-glue", "tool-mute", "tool-zoom", "tool-timewarp"};
		// The note context menu's Tools submenu, with the same tools and localized labels.
		constexpr std::array<const char*, 11> g_toolMenuItems = {
			R"(<menuitem key-tool="objectSelection" data-i18n="toolbar.objectSelection">Object Selection</menuitem>)",
			R"(<menuitem key-tool="rangeSelection" data-i18n="toolbar.rangeSelection">Range Selection</menuitem>)",
			R"(<menuitem key-tool="draw" data-i18n="toolbar.draw">Draw</menuitem>)",
			R"(<menuitem key-tool="line" data-i18n="toolbar.line">Line</menuitem>)",
			R"(<menuitem key-tool="erase" data-i18n="toolbar.erase">Erase</menuitem>)",
			R"(<menuitem key-tool="trim" data-i18n="keyEditorMenu.trim">Trim</menuitem>)",
			R"(<menuitem key-tool="split" data-i18n="toolbar.split">Split</menuitem>)",
			R"(<menuitem key-tool="glue" data-i18n="toolbar.glue">Glue</menuitem>)",
			R"(<menuitem key-tool="mute" data-i18n="toolbar.mute">Mute</menuitem>)",
			R"(<menuitem key-tool="zoom" data-i18n="toolbar.zoom">Zoom</menuitem>)",
			R"(<menuitem key-tool="timeWarp" data-i18n="toolbar.timeWarp">Time Warp</menuitem>)",
		};
		constexpr const char* g_drumstickMenuItem =
			R"(<menuitem key-tool="draw" data-i18n="keyEditorMenu.drumstick">Drumstick</menuitem>)";
		// The line tool's modes (p. 1186), its menu's.
		constexpr std::array<std::pair<const char*, const char*>, 6> g_lineModes = {{
			{"line", "lineMode.line"},
			{"parabola", "lineMode.parabola"},
			{"sine", "lineMode.sine"},
			{"triangle", "lineMode.triangle"},
			{"square", "lineMode.square"},
			{"paint", "lineMode.paint"},
		}};

		// The Length Quantize menu (p. 1196): Quantize Link, then note values; the drum editor's Insert Length also
		// has Drum-Map Link (p. 1240).
		constexpr std::array<const char*, 12> g_lengths = {
			"link", "drumMap", "1/1", "1/2", "1/4", "1/8", "1/16", "1/32", "1/64", "1/4T", "1/8T", "1/16T"};

		const char* lengthLabelId(const std::string& length)
		{
			if (length == "link")
				return "keyEditor.quantizeLink";
			return length == "drumMap" ? "keyEditor.drumMapLink" : nullptr;
		}

		// The drum editor's tools (p. 1224): no trim, split or glue; the draw tool is the drumstick. The mute tool
		// mutes notes (p. 1243) and on the Articulations lane, as the key editor's (#679, #1684).
		bool drumTool(KeyTool tool)
		{
			return tool != KeyTool::Trim && tool != KeyTool::Split && tool != KeyTool::Glue;
		}

		// The step and MIDI input buttons (p. 1197): editor.set's settings they toggle.
		struct Input
		{
			const char* setting;
			const char* titleId;
			const char* labelId;
		};
		constexpr std::array<Input, 9> g_inputs = {{
			{"stepInput", "keyEditor.input.stepInput", "keyEditor.input.step"},
			{"midiInput", "keyEditor.input.midiInput", "keyEditor.input.midi"},
			{"moveInsert", "keyEditor.input.moveInsert", "keyEditor.input.insert"},
			{"recordPitch", "keyEditor.input.recordPitch", "keyEditor.input.pitch"},
			{"recordVelocity", "keyEditor.input.recordNoteOn", "keyEditor.input.on"},
			{"recordReleaseVelocity", "keyEditor.input.recordNoteOff", "keyEditor.input.off"},
			{"keepNotes", "keyEditor.input.keepNotes", "keyEditor.input.keep"},
			{"autoSelectControllers", "keyEditor.input.autoSelect", "keyEditor.input.auto"},
			{"acousticFeedback", "keyEditor.input.acousticFeedback", "keyEditor.input.feedback"},
		}};

		// The expression editor's first ten labels, by engine::g_pointExpressionNames; the rest are MIDI controllers.
		constexpr std::array<const char*, 10> g_expressionLabels = {"keyEditor.expression.volume",
			"keyEditor.expression.pan", "keyEditor.expression.tuning", "keyEditor.expression.vibrato",
			"keyEditor.expression.expression", "keyEditor.expression.brightness", "keyEditor.expression.pressure",
			"keyEditor.expression.pitchbend", "keyEditor.expression.aftertouch", "keyEditor.expression.polyPressure"};

		std::string knownExpressionLabel(const StringTable& strings, size_t index)
		{
			if (index < g_expressionLabels.size())
				return strings.text(g_expressionLabels.at(index));
			return strings.text(
				"keyEditor.ccNumber", {{"number", std::string(engine::g_pointExpressionNames.at(index)).substr(2)}});
		}

		// The transpose palette (p. 1195): semitones and their key commands.
		struct Transpose
		{
			int semitones;
			const char* titleId;
			const char* label;
			const char* command;
		};
		constexpr std::array<Transpose, 4> g_transpose = {{
			{1, "keyEditorMenu.moveUp", "+1", "keyEditor.transposeUp"},
			{-1, "keyEditorMenu.moveDown", "-1", "keyEditor.transposeDown"},
			{12, "keyEditorMenu.moveUpMore", "+12", "keyEditor.transposeOctaveUp"},
			{-12, "keyEditorMenu.moveDownMore", "-12", "keyEditor.transposeOctaveDown"},
		}};

		bool black(int pitch)
		{
			const int key = pitch % 12;
			return key == 1 || key == 3 || key == 6 || key == 8 || key == 10;
		}

		// A key of the keyboard beside the grid of pitch rows, top and height in rows from the keyboard's top. A black
		// key is its pitch's row. The 7 white keys of an octave share its 12 rows equally, as on a piano, from the
		// bottom of the C's row up; the keyboard's top cuts the last octave's highest white key.
		std::pair<double, double> keyRows(int pitch)
		{
			if (black(pitch))
				return {static_cast<double>(g_pitches - 1 - pitch), 1.0};
			constexpr double share = 12.0 / 7.0;
			const int octave = pitch - (pitch % 12);
			int white = 0;
			for (int each = octave; each < pitch; ++each)
				white += black(each) ? 0 : 1;
			const double bottom = octave + (white * share);
			const double top = std::min(bottom + share, static_cast<double>(g_pitches));
			return {g_pitches - top, top - bottom};
		}

		std::string attribute(const Rml::Element& element, const char* name)
		{
			return element.GetAttribute<Rml::String>(name, "");
		}

		uint64_t idAttribute(const Rml::Element& element, const char* name)
		{
			const std::string value = attribute(element, name);
			return value.empty() ? 0 : std::stoull(value);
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

		void setInner(Rml::Element* element, const std::string& rml)
		{
			if (element != nullptr && element->GetInnerRML() != rml)
				element->SetInnerRML(rml);
		}

		Rml::Property percent(double value)
		{
			return {static_cast<float>(value), Rml::Unit::PERCENT};
		}

		Rml::Property dp(float value)
		{
			return {value, Rml::Unit::DP};
		}

		int64_t ticksOf(const Json& track, int64_t value, const TimeContext& time)
		{
			if (track.value("timeBase", std::string("musical")) == "linear")
				return time.tempo.toTicks(value, time.sampleRate);
			return value;
		}

		// The chord track's chord events, by position in project ticks, for the Event Colors' Scale/Chords scheme
		// (pp. 1133, 1205-1207): each event's position as its track's time base converts it.
		std::vector<std::pair<int64_t, const Json*>> chordEventsOf(const Json& project, const TimeContext& time)
		{
			std::vector<std::pair<int64_t, const Json*>> events;
			const auto chords = project.find("chords");
			if (chords == project.end())
				return events;
			const Json* track = nullptr;
			const uint64_t trackId = chords->value("track", uint64_t{0});
			for (const Json& item : project.at("tracks"))
				if (item.at("id").get<uint64_t>() == trackId)
					track = &item;
			if (track == nullptr)
				return events;
			for (const Json& event : chords->at("events"))
				events.emplace_back(ticksOf(*track, event.at("position").get<int64_t>(), time), &event);
			std::sort(events.begin(), events.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
			return events;
		}

		// The Scale/Chords scheme's index of a pitch at a position (pp. 1133, 1205-1207), in the chord event playing
		// there, as the Scale Assistant's Use Chord Track takes the current chord and scale: 0 in the chord and the
		// scale, 1 in the chord only, 2 in the scale only, 3 in neither.
		size_t scaleChordsIndex(int pitch, int64_t at, const std::vector<std::pair<int64_t, const Json*>>& chords)
		{
			const Json* event = nullptr;
			for (const auto& [position, item] : chords)
			{
				if (position > at)
					break;
				event = item;
			}
			if (event == nullptr)
				return 3;
			bool inChord = false;
			if (const auto chord = engine::midi::parseChord(event->value("chord", std::string()));
				chord && chord->root >= 0)
			{
				const int step = (((pitch - chord->root) % 12) + 12) % 12;
				for (const int interval : engine::midi::chordIntervals(*chord))
					if (interval == step)
						inChord = true;
			}
			bool inScale = false;
			if (const auto scale = engine::midi::parseScale(event->value("scale", std::string())); scale)
			{
				const int step = (((pitch - scale->root) % 12) + 12) % 12;
				for (const int interval : engine::midi::scaleSteps(scale->type))
					if (interval == step)
						inScale = true;
			}
			if (inChord && inScale)
				return 0;
			if (inChord)
				return 1;
			if (inScale)
				return 2;
			return 3;
		}

		Json noteChange(uint64_t id)
		{
			return {{"id", id}};
		}

		// A pitch typed: a number 0-127 or a name such as C1 or d#3.
		std::optional<int> parsePitch(const std::string& text)
		{
			for (int pitch = 0; pitch < g_pitches; ++pitch)
				if (text == std::to_string(pitch))
					return pitch;
			return engine::midi::pitchFromName(text);
		}

		// Whether the expression lines built for a pixel of `built` ticks are off by more than about a pixel at
		// `pixel`: it has a quarter more or fewer (#1716).
		bool linesOff(int64_t pixel, int64_t built)
		{
			return std::abs(pixel - built) * 4 > built;
		}

		// Whether the answer to an edit of the expression editor says it changed points: note.replaceExpression
		// returns the notes whose points changed, a history.transaction each of its commands' results. A refused edit
		// changed nothing; an answer of another form counts as a change.
		bool changedExpression(const engine::Result& result)
		{
			if (!result.ok())
				return false;
			const auto changed = [](const Json& value)
			{
				const auto notes = value.is_object() ? value.find("notes") : value.end();
				return notes == value.end() || !notes->is_array() || !notes->empty();
			};
			const Json& value = result.value;
			const auto results = value.is_object() ? value.find("results") : value.end();
			if (results == value.end() || !results->is_array())
				return changed(value);
			return std::any_of(results->begin(), results->end(), changed);
		}
	}

	const char* keyToolName(KeyTool tool)
	{
		for (const auto& [each, name] : g_tools)
			if (each == tool)
				return name;
		return "objectSelection";
	}

	std::optional<KeyTool> keyToolFromName(const std::string& name)
	{
		for (const auto& [tool, each] : g_tools)
			if (name == each)
				return tool;
		return std::nullopt;
	}

	std::string menuIdSuffix(const std::string& view)
	{
		if (view == "lower" || view == "window")
			return {};
		std::string suffix = "-" + view;
		std::replace(suffix.begin(), suffix.end(), ':', '-');
		return suffix;
	}

	KeyEditor::KeyEditor(
		EngineBinding& binding, const StringTable& strings, Rml::Element& root, std::string view, bool drum)
		: m_binding(binding), m_strings(strings), m_root(root.GetObserverPtr()), m_name(std::move(view)),
		  m_menuSuffix(menuIdSuffix(m_name)), m_drum(drum), m_inPlace(m_name.rfind("inPlace:", 0) == 0),
		  m_autoScroll(binding, g_editorAutoScrollKey,
			  [this]
			  {
				  showAutoScroll();
				  followCursor();
			  })
	{
		// The tools' buttons and the toolbox's items: icons with their titles, as the project window's toolbar and
		// toolbox show them, so that the toolbar fits its rows at a small window (#2169). The drum editor's draw
		// button keeps its Drumstick label: there is no icon for it. The in-place editor is the project window's
		// timeline in its track's row (p. 1259) and zooms only vertically, from its keyboard (p. 1261): no Zoom
		// tool there.
		const bool inPlace = m_inPlace;
		const auto toolsRml = [drum, inPlace, &strings](bool button)
		{
			const char* tag = button ? "button" : "menuitem";
			std::string rml;
			for (size_t i = 0; i < g_tools.size(); ++i)
			{
				if (inPlace && g_tools[i].first == KeyTool::Zoom)
					continue;
				if (drum && !drumTool(g_tools[i].first))
					continue;
				const bool drumstick = drum && g_tools[i].first == KeyTool::Draw;
				const std::string title = Rml::StringUtilities::EncodeRml(
					strings.text(drumstick ? "keyEditorMenu.drumstick" : g_toolTitleIds[i]));
				const std::string classes = button ? "key-tool" : "";
				if (drumstick)
				{
					rml += std::string("<") + tag + R"( class=")" + classes + R"(" key-tool=")" + g_tools[i].second;
					rml += R"(" title=")";
					rml += title;
					rml += R"(">)";
					rml += title;
					rml += "</";
					rml += tag;
					rml += ">";
				}
				else
				{
					rml += std::string("<") + tag + R"( class=")" + classes + (button ? " icon-only" : "");
					rml += R"(" key-tool=")";
					rml += g_tools[i].second;
					rml += R"(" title=")";
					rml += title;
					rml += R"(">)";
					rml += R"(<svg class="icon" src="../icons/)";
					rml += g_toolIcons[i];
					rml += R"(.svg"/></)";
					rml += tag;
					rml += ">";
				}
			}
			return rml;
		};
		const std::string tools = toolsRml(true);
		std::string transpose;
		for (const Transpose& each : g_transpose)
			transpose += R"(<button class="key-transpose" semitones=")" + std::to_string(each.semitones) +
				R"(" command=")" + each.command + R"(" title=")" +
				Rml::StringUtilities::EncodeRml(m_strings.text(each.titleId)) + R"(">)" + each.label + "</button>";
		// The toolbar's and the info line's sections, which their setup panes show, hide and order (p. 1575): sets of
		// their own for the key editor, the drum editor and the in-place editors (docs/features/docking.md).
		std::string kind = drum ? "drumEditor" : "keyEditor";
		if (m_name.rfind("inPlace:", 0) == 0)
			kind = "inPlace";
		const auto section = [&strings](
								 const char* id, const char* labelId, const std::string& content, bool hidden = false)
		{
			return std::string(R"(<div class="toolbar-section" section=")") + id + R"(" label=")" +
				Rml::StringUtilities::EncodeRml(strings.text(labelId)) + (hidden ? R"(" default="hidden">)" : R"(">)") +
				content + "</div>";
		};
		std::string inputs; // Step Input and MIDI Input with their options, then Auto Select and Acoustic Feedback
		for (const Input& each : g_inputs)
		{
			const std::string button = std::string(R"(<button class="key-input" setting=")") + each.setting +
				R"(" title=")" + Rml::StringUtilities::EncodeRml(m_strings.text(each.titleId)) + R"(">)" +
				Rml::StringUtilities::EncodeRml(m_strings.text(each.labelId)) + "</button>";
			if (each.setting == std::string("autoSelectControllers"))
				inputs = section("stepInput", "keyEditor.input.stepInput", inputs) +
					section("autoSelect", "keyEditor.input.autoSelect", button);
			else if (each.setting == std::string("acousticFeedback"))
				inputs += section("acousticFeedback", each.titleId, button);
			else
				inputs += button;
		}
		std::string info;
		for (const auto& [field, labelId] : std::vector<std::pair<const char*, const char*>>{
				 {"start", "undo.field.start"}, {"end", "undo.field.end"}, {"length", "undo.field.length"},
				 {"pitch", "undo.field.pitch"}, {"articulations", "keyEditorMenu.articulations"},
				 {"lyric", "keyEditor.lyric"}, {"velocity", "undo.field.velocity"},
				 {"releaseVelocity", "undo.field.offVelocity"}, {"channel", "undo.field.channel"}})
		{
			const std::string label = Rml::StringUtilities::EncodeRml(m_strings.text(labelId));
			info += std::string(R"(<div class="info-field" info-field=")") + field + R"(" section=")" + field +
				R"(" label=")" + label + R"("><span class="info-label">)";
			info += label;
			info += std::string(R"(</span><textdisplay class="display" data-i18n-user="" field=")") + field + R"("/>)" +
				// The warning sign for attributes the track's map doesn't have (.unknown, #1580, p. 1291).
				(field == std::string("articulations")
						? R"(<button class="articulation-menu" menu="key-articulations-menu)" + m_menuSuffix +
							R"(" title=")" + Rml::StringUtilities::EncodeRml(m_strings.text("keyEditor.attributes")) +
							R"("><svg class="icon" src="../icons/general-arrow-down.svg"/></button>)"
							R"(<svg class="icon warning articulation-warning" src="../icons/general-warning.svg" )"
							R"(title=")" +
							Rml::StringUtilities::EncodeRml(m_strings.text("keyEditor.notInArticulationMap")) + R"("/>)"
						: std::string()) +
				"</div>";
		}
		// The info line for a selected controller event (p. 1181): its Type, Start, Value, Channel and Curve Type.
		// The first four show; Curve Type is a choice of Step or Ramp, which the info line sets on the selected events.
		for (const auto& [field, labelId] : std::vector<std::pair<const char*, const char*>>{
				 {"controllerType", "keyEditor.type"}, {"controllerStart", "undo.field.start"},
				 {"controllerValue", "undo.field.value"}, {"controllerChannel", "undo.field.channel"}})
		{
			const std::string label = Rml::StringUtilities::EncodeRml(m_strings.text(labelId));
			info += std::string(R"(<div class="info-field" info-field=")") + field + R"(" section=")" + field +
				R"(" label=")" + label + R"("><span class="info-label">)";
			info += label;
			info += std::string(R"(</span><textdisplay class="display" data-i18n-user="" field=")") + field +
				R"(" disabled/></div>)";
		}
		// The voice that Assign Voices to Notes gave the note (reference manual p. 1342).
		const std::string voiceLabel = Rml::StringUtilities::EncodeRml(m_strings.text("keyEditor.voice"));
		info += R"(<div class="info-field" info-field="voice" section="voice" label=")" + voiceLabel +
			R"("><span class="info-label">)" + voiceLabel + R"(</span><select class="display" field="voice" title=")" +
			voiceLabel + R"("/></div>)";
		info += R"(<div class="info-field" info-field="curveType" section="curveType" label=")" +
			Rml::StringUtilities::EncodeRml(m_strings.text("keyEditor.curveType")) + R"(">)" +
			R"(<span class="info-label">)" + Rml::StringUtilities::EncodeRml(m_strings.text("keyEditor.curveType")) +
			R"(</span><select class="display" field="curveType" title=")" +
			Rml::StringUtilities::EncodeRml(m_strings.text("keyEditor.curveType")) + R"(">)" +
			R"(<option value="step">)" + Rml::StringUtilities::EncodeRml(m_strings.text("keyEditor.step")) +
			R"(</option><option value="ramp">)" + Rml::StringUtilities::EncodeRml(m_strings.text("keyEditor.ramp")) +
			R"(</option></select></div>)";
		// The rows of the grid from the highest pitch down, and the piano keyboard beside them: the white keys, then
		// the black keys over them. The C keys are labelled (p. 1204). The drum editor's rows are its drum sounds
		// (render).
		std::string whiteKeys;
		std::string blackKeys;
		std::string rows;
		for (int pitch = g_pitches - 1; pitch >= 0; --pitch)
		{
			const std::string shade = black(pitch) && !drum ? " black" : "";
			if (!drum)
				(black(pitch) ? blackKeys : whiteKeys) += R"(<div class="key-editor-key)" + shade + R"(" pitch=")" +
					std::to_string(pitch) + R"(">)" + (pitch % 12 == 0 ? engine::midi::pitchName(pitch) : "") +
					"</div>";
			rows += R"(<div class="key-editor-row)" + shade + R"("/>)";
		}
		const std::string keys = whiteKeys + blackKeys;
		// An in-place editor's keyboard sits in its track's row of the track list (#1766, reference manual p. 1259),
		// not at the start of the event display: the body gets no keys, and setKeysHost builds them into the row's
		// .track-keyboard instead, once the track list has made it.
		const bool keysOutside = !drum && m_name.rfind("inPlace:", 0) == 0;
		m_keysRml = keys + (drum ? std::string() : std::string(R"(<div class="key-editor-keys-zoom"/>)"));
		const std::string keysBeside =
			keysOutside ? std::string() : R"(<div class="key-editor-keys">)" + m_keysRml + R"(</div>)";
		root.SetClass("drum-editor", drum);
		// Up, Down, Delete and Backspace transpose and delete the selected notes as key commands of this zone, which
		// a press in the note display gives the focus (p. 1214, app::AppUi::addMidiFunctions).
		root.SetAttribute("focuszone", "keyEditor");
		updateOrder();
		root.SetInnerRML(
			R"(<div class="toolbar key-editor-toolbar" data-i18n-help="help.keyEditor.toolbar" sections=")" + kind +
			R"(Toolbar" contextmenu="key-toolbar-setup)" + m_menuSuffix + R"(">)" +
			section("tools", "toolbar.section.tools", tools) + section("transpose", "keyEditor.transpose", transpose) +
			inputs +
			// None of them is in the in-place editor's toolbar (pp. 1259-1260).
			(inPlace ? std::string()
					 : section("snap", "toolbar.section.snap",
						   R"(<button class="key-input icon-only" setting="snap" command="edit.snap" )"
						   R"(title="Snap On/Off" data-i18n-title="toolbar.snap">)"
						   R"(<svg class="icon" src="../icons/general-snap.svg"/></button>)") +
						section("soloEditor", "keyEditor.soloEditor",
							R"(<button class="key-input icon-only" setting="soloEditor" title="Solo Editor" )"
							R"(data-i18n-title="keyEditor.soloEditor">)"
							R"(<svg class="icon" src="../icons/track-solo.svg"/></button>)"
							R"(<button class="key-solo-mode icon-only" menu="key-solo-menu)" +
								m_menuSuffix +
								R"(" title="Solo Editor Mode" data-i18n-title="keyEditor.soloEditorMode">)"
								R"(<svg class="icon" src="../icons/general-arrow-down.svg"/></button>)") +
						section("recordInEditor", "keyEditor.recordInEditor",
							R"(<button class="key-input icon-only" setting="recordInEditor" title="Record in Editor" )"
							R"(data-i18n-title="keyEditor.recordInEditor">)"
							R"(<svg class="icon" src="../icons/track-record-arm.svg"/></button>)") +
						section("insertRetrospective", "keyEditor.insertRetrospective",
							R"(<button class="key-retrospective icon-only" )"
							R"(title="Insert MIDI Retrospective Recording in Editor" )"
							R"(data-i18n-title="keyEditor.insertRetrospective">)"
							R"(<svg class="icon" src="../icons/general-undo.svg"/></button>)") +
						// Hidden at first (p. 1142): the toolbar's context menu shows it.
						section("trackLoop", "trackLoop.independent", trackLoopControls(), true)) +
			section("lengthQuantize", "keyEditor.lengthQuantize",
				R"(<button id="key-length-quantize" menu="key-length-menu)" + m_menuSuffix +
					R"(" title="Length Quantize" data-i18n-title="keyEditor.lengthQuantize"/>)") +
			section("insertVelocity", "keyEditor.insertVelocity",
				R"(<valuefield id="key-insert-velocity" min="1" max="127" default="100" step="1" decimals="0")"
				R"( title="Insert Velocity" data-i18n-title="keyEditor.insertVelocity"/>)") +
			(inPlace ? std::string()
					 : section("autoScroll", "toolbar.section.autoScroll",
						   (m_name == "lower"
								   ? std::string(R"(<button class="key-link-cursors icon-only" link-cursors="" )"
												 R"(command="edit.linkProjectCursors" )"
												 R"(title="Link Project and Lower Zone Editor Cursors" )"
												 R"(data-i18n-title="keyEditor.linkCursors">)"
												 R"(<svg class="icon" src="../icons/general-link.svg"/></button>)")
								   : std::string()) +
							   R"(<button class="key-auto-scroll" auto-scroll="on" command="view.autoScroll" )"
							   R"(title="Auto-Scroll" data-i18n-title="toolbar.autoScroll" )"
							   R"(data-i18n="toolbar.autoScroll">Auto-Scroll</button>)"
							   R"(<button class="key-auto-scroll-settings icon-only" menu="key-auto-scroll-menu)" +
							   m_menuSuffix +
							   R"(" title="Select Auto-Scroll Settings" )"
							   R"(data-i18n-title="toolbar.autoScrollSettings">)"
							   R"(<svg class="icon" src="../icons/general-arrow-down.svg"/></button>)")) +
			section("eventColors", "keyEditor.eventColors",
				R"(<button id="key-event-colors" menu="key-event-colors-menu)" + m_menuSuffix +
					R"(" title="Event Colors" data-i18n-title="keyEditor.eventColors"/>)") +
			// Show Note Expression Data and Double-Click Opens Note Expression Editor (pp. 1303, 1308).
			(drum ? std::string()
				  : section("expression", "menu.midi.noteExpression",
						R"(<button class="key-input" setting="showExpression" )"
						R"(title="Show Note Expression Data" data-i18n-title="keyEditor.showExpressionData" )"
						R"(data-i18n="keyEditor.expression">Expression</button>)"
						R"(<button class="key-input" setting="expressionDoubleClick" )"
						R"(title="Double-Click Opens Note Expression Editor" )"
						R"(data-i18n-title="keyEditor.expressionDoubleClick" )"
						R"(data-i18n="keyEditor.editExpression">Edit Expression</button>)") +
						section("transpositions", "keyEditor.indicateTranspositions",
							R"(<button class="key-input" setting="indicateTranspositions" )"
							R"(title="Indicate Transpositions" data-i18n-title="keyEditor.indicateTranspositions" )"
							R"(data-i18n="keyEditor.transpositions">Transpositions</button>)")) +
			(drum ? section("drumMap", "keyEditor.drumMap",
						R"(<button id="drum-map" menu="drum-map-menu)" + m_menuSuffix +
							R"(" title="Drum Map" data-i18n-title="keyEditor.drumMap"/>)") +
						section("pitchVisibility", "keyEditor.pitchVisibility",
							R"(<button class="key-input" setting="pitchVisibility" )"
							R"(title="Pitch Visibility On/Off" data-i18n-title="keyEditor.pitchVisibilityOnOff" )"
							R"(data-i18n="keyEditor.pitchVisibility">Pitch Visibility</button>)"
							R"(<button id="drum-pitch-options" menu="drum-pitch-menu)" +
								m_menuSuffix +
								R"(" title="Select Pitch Visibility Options" )"
								R"(data-i18n-title="keyEditor.pitchVisibilityOptions" )"
								R"(data-i18n="keyEditor.options">Options</button>)") +
						section("solo", "keyEditor.soloInstrument",
							R"(<button class="key-input" setting="soloInstrument" title="Solo Instrument" )"
							R"(data-i18n-title="keyEditor.soloInstrument" data-i18n="keyEditor.solo">Solo</button>)") +
						section("names", "keyEditor.names",
							R"(<button id="drum-names" menu="drum-names-menu)" + m_menuSuffix +
								R"(" title="Names" data-i18n-title="keyEditor.names"/>)") +
						section("noteLength", "keyEditor.showNoteLength",
							R"(<button class="key-input" setting="showNoteLength" )"
							R"(title="Show Note Length On/Off" data-i18n-title="keyEditor.showNoteLengthOnOff" )"
							R"(data-i18n="keyEditor.noteLength">Note Length</button>)") +
						section("gridType", "toolbar.section.gridType",
							R"(<button id="drum-grid-type" menu="drum-grid-menu)" + m_menuSuffix +
								R"(" title="Grid Type" data-i18n-title="toolbar.gridType"/>)")
				  : "") +
			R"(</div>)" +
			// The status line (pp. 1221, 1230), below the toolbar and above the info line, which the in-place editor
			// has no room for (pp. 1259-1260).
			(inPlace ? std::string()
					 : R"(<div class="status-line key-editor-status">)"
					   R"(<span class="status-field" status="loopStart" title="Track Loop Start"/>)"
					   R"(<span class="status-field" status="loopEnd" title="Track Loop End"/></div>)") +
			R"(<div class="info-line key-editor-info empty" data-i18n-help="help.keyEditor.infoLine" sections=")" +
			kind + R"(InfoLine" contextmenu="key-info-setup)" + m_menuSuffix +
			R"("><span class="info-empty" data-i18n="keyEditor.noObjectSelected">No Object Selected</span>)" + info +
			R"(</div><div class="editor-parts"/>)" + (inPlace ? "" : R"(<div class="key-editor-ruler"/>)") +
			R"(<div class="key-editor-body">)" + keysBeside +
			R"(<div class="key-editor-grid"><div class="key-editor-rows">)" + rows + "</div>" + g_editorGridRml +
			R"(<div class="key-editor-locators off"/><div class="key-editor-marker-lines"/>)"
			R"(<div class="key-editor-notes"/><div class="part-border-lines"/><div class="key-editor-step-cursor off"/>)" +
			(inPlace ? "" : R"(<div class="project-cursor off"/>)") +
			R"(<div class="key-editor-velocity off"/><div class="tool-rectangle"/><div class="key-editor-range"/><div class="key-editor-trim-line"/>)" +
			(drum ? std::string()
				  : R"(<div class="key-expression-editor off"><div class="key-expression-controls">)"
					R"(<button class="key-expression-type" menu="key-expression-menu)" +
						m_menuSuffix +
						R"(" title="Parameter Selection" )"
						R"(data-i18n-title="keyEditor.parameterSelection"/>)" +
						R"(<button class="key-input toggle text" setting="expressionOneShot" title="One-Shot Mode" )"
						R"(data-i18n-title="keyEditor.oneShotMode" data-i18n="keyEditor.oneShot">One-Shot</button>)"
						R"(<button class="key-input toggle text" setting="expressionHorizontalSnap" )"
						R"(title="Horizontal Snap" data-i18n-title="keyEditor.horizontalSnap" )"
						R"(data-i18n="keyEditor.snap">Snap</button></div><div class="key-expression-area"/></div>)") +
			R"(</div></div>)" +
			R"(<div class="key-editor-hscroll off"><scrollbarhorizontal class="key-editor-hscroll-control">)"
			R"(<slidertrack class="key-editor-hscroll-track"/><sliderbar class="key-editor-hscroll-thumb"/>)"
			R"(</scrollbarhorizontal></div>)"
			R"(<div class="controller-lanes"/>)");
		localize(root, m_strings); // the toolbar's and the info line's help texts (#1869)
		if (Rml::Element* statusLine = root.QuerySelector(".key-editor-status"))
			m_statusLine = statusLine->GetObserverPtr();
		Rml::ElementList toolbarSections;
		root.QuerySelectorAll(toolbarSections, ".toolbar-section");
		for (Rml::Element* toolbarSection : toolbarSections)
			toolbarSection->SetAttribute("help",
				m_strings.text(
					std::string("help.keyEditor.") + toolbarSection->GetAttribute<Rml::String>("section", "")));
		if (Rml::Element* keysElement = root.QuerySelector(".key-editor-keys"))
		{
			buildKeys(*keysElement);
			m_keys = keysElement->GetObserverPtr();
		}
		m_lanes =
			std::make_unique<ControllerLanes>(binding, m_strings, *root.QuerySelector(".controller-lanes"), m_name);
		m_lanes->setFeedback([this](std::optional<int> pitch, int velocity) { sound(pitch, velocity); });
		m_lanes->setCursorChanged([this] { cursorMoved(); });
		m_lanes->setSnap([this] { return snaps(); });
		if (!m_inPlace)
			addRuler(root);
		Rml::ElementDocument* document = root.GetOwnerDocument();
		const Rml::ElementPtr holder = document->CreateElement("div");
		std::string items;
		for (const char* length : g_lengths)
			if (drum || std::string(length) != "drumMap")
			{
				const char* labelId = lengthLabelId(length);
				items += std::string(R"(<menuitem type="toggle" length=")") + length +
					(labelId == nullptr ? R"(" data-i18n-user="">)" : R"(">)") +
					Rml::StringUtilities::EncodeRml(labelId != nullptr ? m_strings.text(labelId) : length) +
					"</menuitem>";
			}
		std::string modes;
		for (const auto& [mode, labelId] : g_lineModes)
			modes += std::string(R"(<menuitem type="toggle" line-mode=")") + mode + R"(">)" +
				Rml::StringUtilities::EncodeRml(m_strings.text(labelId)) + "</menuitem>";
		// The toolbox: the toolbar's tools, as its buttons show them.
		std::vector<ToolboxItem> toolboxItems;
		toolboxItems.reserve(g_tools.size());
		for (size_t i = 0; i < g_tools.size(); ++i)
		{
			if (inPlace && g_tools[i].first == KeyTool::Zoom)
				continue;
			if (drum && !drumTool(g_tools[i].first))
				continue;
			const bool drumstick = drum && g_tools[i].first == KeyTool::Draw;
			const std::string title = m_strings.text(drumstick ? "keyEditorMenu.drumstick" : g_toolTitleIds[i]);
			toolboxItems.push_back({g_tools[i].second, title, drumstick ? std::string() : std::string(g_toolIcons[i]),
				drumstick ? m_strings.text("keyEditorMenu.drumstick") : std::string()});
		}
		// The expression editor's Parameter Selection (p. 1309).
		std::string expressions;
		for (size_t i = 0; i < engine::g_pointExpressionNames.size(); ++i)
			expressions += std::string(R"(<menuitem type="toggle" expression-type=")") +
				engine::g_pointExpressionNames[i] + R"(">)" +
				Rml::StringUtilities::EncodeRml(knownExpressionLabel(m_strings, i)) + "</menuitem>";
		// The note display's context menu, opened on the other right click (p. 65): the toolbox's tools and the
		// note editing commands, acting on the clicked note or the selection. Its articulations submenu is filled on
		// a right click, and its items are enabled by updateNoteMenu.
		std::string noteTools;
		for (size_t i = 0; i < g_tools.size(); ++i)
		{
			if (inPlace && g_tools[i].first == KeyTool::Zoom)
				continue;
			if (drum && !drumTool(g_tools[i].first))
				continue;
			noteTools += drum && g_tools[i].first == KeyTool::Draw ? g_drumstickMenuItem : g_toolMenuItems[i];
		}
		const std::string noteMenu = R"(<menu id="key-note-menu)" + m_menuSuffix +
			R"("><menuitem id="key-note-tools-submenu)" + m_menuSuffix +
			R"("><span data-i18n="menu.eventDisplay.tools">Tools</span><menu>)" + noteTools +
			R"(</menu></menuitem><menuseparator/>)"
			R"(<menuitem note-action="cut" key-command="keyEditor.cut" data-i18n="menu.edit.cut">Cut</menuitem>)"
			R"(<menuitem note-action="copy" key-command="keyEditor.copy" data-i18n="menu.edit.copy">Copy</menuitem>)"
			R"(<menuitem note-action="paste" key-command="keyEditor.paste" data-i18n="menu.edit.paste">Paste</menuitem>)"
			R"(<menuitem note-action="delete" key-command="keyEditor.delete" data-i18n="menu.edit.delete">Delete</menuitem>)"
			R"(<menuseparator/>)"
			R"(<menuitem note-action="mute" key-command="edit.mute" data-i18n="menu.edit.mute">Mute</menuitem>)"
			R"(<menuitem note-action="unmute" key-command="edit.unmute" data-i18n="menu.edit.unmute">Unmute</menuitem>)"
			R"(<menuseparator/>)"
			R"(<menuitem note-action="quantize" key-command="edit.quantize" data-i18n="menu.edit.quantize">)"
			R"(Quantize</menuitem>)"
			R"(<menuitem id="key-note-transpose-submenu)" +
			m_menuSuffix +
			R"("><span data-i18n="keyEditorMenu.transpose">Transpose</span><menu>)"
			R"(<menuitem note-action="transpose" semitones="1" key-command="keyEditor.transposeUp" )"
			R"(data-i18n="keyEditorMenu.moveUp">Move Up</menuitem>)"
			R"(<menuitem note-action="transpose" semitones="-1" key-command="keyEditor.transposeDown" )"
			R"(data-i18n="keyEditorMenu.moveDown">Move Down</menuitem>)"
			R"(<menuitem note-action="transpose" semitones="12" key-command="keyEditor.transposeOctaveUp" )"
			R"(data-i18n="keyEditorMenu.moveUpMore">Move Up More</menuitem>)"
			R"(<menuitem note-action="transpose" semitones="-12" key-command="keyEditor.transposeOctaveDown" )"
			R"(data-i18n="keyEditorMenu.moveDownMore">Move Down More</menuitem></menu></menuitem>)" +
			(drum ? std::string()
				  : R"(<menuitem id="key-note-expression-submenu)" + m_menuSuffix +
						R"("><span data-i18n="menu.midi.noteExpression">Note Expression</span><menu>)"
						R"(<menuitem note-action="editExpression" data-i18n="keyEditorMenu.editNoteExpression">)"
						R"(Edit Note Expression</menuitem>)"
						R"(<menuitem note-action="convertToNoteExpression" )"
						R"(data-i18n="menu.midi.convertToNoteExpression">Convert to Note Expression</menuitem>)"
						R"(</menu></menuitem>)") +
			R"(<menuitem id="key-note-articulations-submenu)" + m_menuSuffix +
			R"("><span data-i18n="keyEditorMenu.articulations">Articulations</span>)"
			R"(<menu id="key-note-articulations-menu)" +
			m_menuSuffix + R"(" class="note-articulations"/></menuitem></menu>)";
		holder->SetInnerRML(R"(<menu id="key-length-menu)" + m_menuSuffix + R"(">)" + items +
			R"(</menu><menu id="key-line-menu)" + m_menuSuffix + R"(">)" + modes +
			R"(</menu><menu id="key-editor-toolbox)" + m_menuSuffix + R"(" class="toolbox"/>)" +
			(drum ? R"(<menu id="drum-map-menu)" + m_menuSuffix + R"("/><menu id="drum-pitch-menu)" + m_menuSuffix +
						R"("><menuitem type="toggle" visible-sounds="withEvents" )"
						R"(data-i18n="keyEditor.showDrumSoundsWithEvents">Show Drum Sounds with Events</menuitem>)"
						R"(<menuitem type="toggle" visible-sounds="inUse" )"
						R"(data-i18n="keyEditor.showDrumSoundsInUse">Show Drum Sounds in Use by Instrument</menuitem>)"
						R"(<menuitem type="toggle" setting="reverseSounds" )"
						R"(data-i18n="keyEditor.reverseDrumSounds">Reverse Drum Sound List</menuitem></menu>)"
						R"(<menu id="drum-grid-menu)" +
						m_menuSuffix +
						R"("><menuitem type="toggle" grid-type="quantize" data-i18n="gridType.quantize">)"
						R"(Use Quantize</menuitem>)"
						R"(<menuitem type="toggle" grid-type="zoom" data-i18n="gridType.adaptToZoom">)"
						R"(Adapt to Zoom</menuitem>)"
						R"(<menuitem type="toggle" grid-type="drumMap" data-i18n="keyEditor.useDrumMapSnap">)"
						R"(Use Snap from Drum Map</menuitem></menu>)"
						R"(<menu id="drum-names-menu)" +
						m_menuSuffix +
						R"("><menuitem type="toggle" name-list="none" data-i18n="keyEditor.noNames">No Names)"
						R"(</menuitem><menuitem type="toggle" name-list="gm" data-i18n="keyEditor.gmDefault">)"
						R"(GM Default</menuitem>)"
						R"(<menuitem type="toggle" name-list="pads" data-i18n="keyEditor.padNames">Pad Names</menuitem>)"
						R"(<menuitem type="toggle" name-list="device" data-i18n="keyEditor.deviceNames">)"
						R"(Device Names</menuitem></menu>)"
				  : R"(<menu id="key-expression-menu)" + m_menuSuffix + R"(">)" + expressions + "</menu>") +
			// The Event Colors menu (pp. 1133-1134), and Setup for the schemes with colors of their own.
			R"(<menu id="key-event-colors-menu)" + m_menuSuffix +
			R"("><menuitem type="toggle" event-colors="velocity" data-i18n="keyEditor.eventColor.velocity">)"
			R"(Velocity</menuitem>)"
			R"(<menuitem type="toggle" event-colors="pitch" data-i18n="keyEditor.eventColor.pitch">Pitch</menuitem>)"
			R"(<menuitem type="toggle" event-colors="channel" data-i18n="keyEditor.eventColor.channel">)"
			R"(Channel</menuitem>)"
			R"(<menuitem type="toggle" event-colors="part" data-i18n="keyEditor.eventColor.part">Part</menuitem>)"
			R"(<menuitem type="toggle" event-colors="gridMatch" data-i18n="keyEditor.eventColor.gridMatch">)"
			R"(Grid Match</menuitem>)"
			R"(<menuitem type="toggle" event-colors="soundSlot" data-i18n="keyEditor.eventColor.soundSlot">)"
			R"(Sound Slot</menuitem>)"
			R"(<menuitem type="toggle" event-colors="voice" data-i18n="keyEditor.eventColor.voice">Voice</menuitem>)"
			R"(<menuitem type="toggle" event-colors="scaleChords" data-i18n="keyEditor.eventColor.scaleChords">)"
			R"(Scale/Chords</menuitem>)"
			R"(<menuitem event-colors-setup="" data-i18n="editor.setup">Setup...</menuitem></menu>)" +
			// The toolbar's and the info line's setup panes.
			setupPaneRml("key-toolbar-setup" + m_menuSuffix, kind + "Toolbar") +
			setupPaneRml("key-info-setup" + m_menuSuffix, kind + "InfoLine") +
			// The object selection tool's sizing modes (pp. 266, 1214, #1856).
			R"(<menu id="key-select-menu)" + m_menuSuffix +
			R"("><menuitem type="toggle" sizing="normal" data-i18n="objectSelection.normal">)"
			R"(Normal Sizing</menuitem>)"
			R"(<menuitem type="toggle" sizing="timeStretch" data-i18n="objectSelection.timeStretch">)"
			R"(Sizing Applies Time Stretch</menuitem></menu>)" +
			// Solo Editor Mode (p. 1191).
			R"(<menu id="key-solo-menu)" + m_menuSuffix +
			R"("><menuitem type="toggle" solo-mode="allParts" data-i18n="keyEditor.soloAllParts">)"
			R"(Solo All Parts</menuitem>)"
			R"(<menuitem type="toggle" solo-mode="editingMode" data-i18n="keyEditor.soloFollowsMode">)"
			R"(Solo follows 'Part Editing Mode'</menuitem></menu>)" +
			noteMenu +
			// Auto-Scroll's settings (p. 1192), and the ruler's time formats (pp. 69, 1132).
			R"(<menu id="key-auto-scroll-menu)" + m_menuSuffix +
			R"("><menuitem type="toggle" auto-scroll="page" data-i18n="autoScroll.page">Page Scroll</menuitem>)"
			R"(<menuitem type="toggle" auto-scroll="stationary" data-i18n="autoScroll.stationaryCursor">)"
			R"(Stationary Cursor</menuitem><menuseparator/>)"
			R"(<menuitem type="toggle" auto-scroll="suspend" data-i18n="autoScroll.suspendWhenEditing">)"
			R"(Suspend Auto-Scroll when Editing</menuitem></menu><menu id="key-ruler-format-menu)" +
			m_menuSuffix + R"(">)" + EditorRuler::formatItems(m_strings) + "</menu>" +
			// The info line's attributes (renderInfo), the last menu.
			R"(<menu id="key-articulations-menu)" + m_menuSuffix + R"("/>)");
		while (holder->HasChildNodes())
		{
			Rml::Element* menu = document->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
			if (!menu->IsClassSet("toolbox"))
				menu->AddEventListener(Rml::EventId::Click, this);
			m_menus.push_back(menu->GetObserverPtr());
			if (!menu->HasAttribute("help"))
				menu->SetAttribute("help", m_strings.text("help.keyEditor.menu"));
			localize(*menu, m_strings);
			if (menu->GetId() == "key-note-menu" + m_menuSuffix)
			{
				m_noteMenu = menu->GetObserverPtr();
				if (Rml::Element* articulations = menu->QuerySelector(".note-articulations"))
					m_noteArticulations = articulations->GetObserverPtr();
			}
		}
		if (Rml::Element* menu = m_menus.size() > 2 ? m_menus[2].get() : nullptr)
			if (Rml::Element* grid = root.QuerySelector(".key-editor-grid"))
				m_toolbox = std::make_unique<Toolbox>(m_binding, *menu, *grid, "key-tool", toolboxItems,
					[this](const std::string& name)
					{
						if (const std::optional<KeyTool> chosen = keyToolFromName(name))
							setTool(*chosen);
					});
		if (m_toolbox)
			m_toolbox->setOtherMenu("key-note-menu" + m_menuSuffix);
		sectionsAdded(root);
		for (const Rml::ObserverPtr<Rml::Element>& menu : m_menus)
			if (Rml::Element* pane = menu.get(); pane != nullptr && pane->IsClassSet("setup-pane"))
				sectionsAdded(*pane);
		for (const Rml::EventId event : g_rootEvents)
			root.AddEventListener(event, this);
		document->AddEventListener(Rml::EventId::Mouseup, this);
		document->AddEventListener(Rml::EventId::Mouseout, this);
		// Modifier keys going down and up anywhere in the window change the pointer while the mouse rests (#1857).
		document->AddEventListener(Rml::EventId::Keydown, this);
		document->AddEventListener(Rml::EventId::Keyup, this);
		// In the capture phase: a press anywhere in the document ends a lost gesture before anything hears it.
		document->AddEventListener(Rml::EventId::Mousedown, this, true);
		m_document = document->GetObserverPtr();
		setTool(KeyTool::ObjectSelection);

		m_subscriptions.push_back(m_binding.on("settings.changed",
			[this](const engine::Event& event)
			{
				const Json& values = event.data.at("values");
				if (const auto colors = values.find("ui.eventColors"); colors != values.end())
					showSchemeColors(*colors);
				if (const auto curve = values.find("editing.stretchCurve"); curve != values.end())
					m_stretchCurve = curve->get<double>();
				if (const auto mode = values.find("ui.markerLines"); mode != values.end())
				{
					m_markerMode = markerLineMode(*mode);
					m_markerModeKnown = true;
					updateMarkers();
				}
				if (const auto rate = values.find(g_userFramesPerSecondKey);
					rate != values.end() && rate->is_number_integer())
				{
					m_userFramesKnown = true;
					setUserFrames(rate->get<int>());
				}
			}));
		m_binding.send("settings.get", {{"key", "editing.stretchCurve"}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					m_stretchCurve = result.value.at("value").get<double>();
			});
		m_binding.send("settings.get", {{"key", "ui.markerLines"}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok() || m_markerModeKnown) // newer changes win
					return;
				m_markerMode = markerLineMode(result.value.at("value"));
				updateMarkers();
			});
		m_binding.send("settings.get", {{"key", "ui.eventColors"}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok() && m_schemeColors.empty()) // newer changes win
					showSchemeColors(result.value.at("value"));
			});
		m_binding.send("settings.get", {{"key", g_userFramesPerSecondKey}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok() || m_userFramesKnown ||
					!result.value.at("value").is_number_integer())
					return;
				setUserFrames(result.value.at("value").get<int>());
			});
		m_subscriptions.push_back(m_binding.on("midi.changed", [this](const engine::Event&) { askPorts(); }));
		// The settings of the nudge grid, which can be linked to the snap grid: they make no undo step, so no project
		// read follows them.
		m_subscriptions.push_back(m_binding.on("snap.changed",
			[this](const engine::Event& event)
			{
				m_snapSettings = engine::snapSettingsFrom(event.data, m_snapSettings);
				m_snapHanded = m_binding.handed();
				refreshGrid();
			}));
		m_subscriptions.push_back(m_binding.on("metronome.changed",
			[this](const engine::Event& event)
			{
				takeClickPatterns(event.data);
				refreshGrid();
			}));
		m_subscriptions.push_back(m_binding.on("nudge.changed",
			[this](const engine::Event& event)
			{
				m_nudgeSettings = engine::nudgeSettingsFrom(event.data, m_nudgeSettings);
				m_nudgeHanded = m_binding.handed();
			}));
		// The project's primary time format (project.setTimeFormat, project.changed): the info line follows it while
		// the view's timeFormat is "project" (pp. 69, 1132, 1199).
		m_subscriptions.push_back(m_binding.on("project.changed",
			[this](const engine::Event& event)
			{
				if (!event.data.contains("timeFormat"))
					return;
				const std::string format = event.data.at("timeFormat").get<std::string>();
				if (m_project.value("timeFormat", std::string()) == format)
					return;
				m_project["timeFormat"] = format;
				show(m_project, m_view, m_read);
			}));
		// Hiding or showing a marker track in the Visibility tab takes its marker lines away or brings them back
		// (#2752); the setting is no undo step, so no project read follows it.
		m_subscriptions.push_back(m_binding.on("trackVisibility.changed",
			[this](const engine::Event& event)
			{
				if (!m_project.contains("tracks"))
					return;
				m_project["trackVisibility"]["hidden"] = event.data.at("hidden");
				updateMarkers();
			}));
		// The drum sound list follows the drum maps as they change from anywhere (MCP, Lua, the setup): the events
		// carry the map, so the list shows a change without waiting for a project read.
		for (const char* name : {"drumMap.added", "drumMap.changed", "drumMap.removed"})
			m_subscriptions.push_back(m_binding.on(name,
				[this, removed = std::string(name) == "drumMap.removed"](const engine::Event& event)
				{
					const auto maps = m_project.find("drumMaps");
					if (maps == m_project.end() || !maps->is_array())
						return;
					const Json& changed = event.data.at("map");
					const uint64_t id =
						changed.is_object() ? changed.at("id").get<uint64_t>() : changed.get<uint64_t>();
					Json updated = Json::array();
					for (const Json& map : *maps)
						if (map.at("id") != id)
							updated.push_back(map);
					if (!removed)
						updated.push_back(changed);
					m_project["drumMaps"] = std::move(updated);
					if (m_drum)
						show(m_project, m_view, m_read);
				}));
		// The note context menu's Paste follows the lane clipboard.
		m_subscriptions.push_back(m_binding.on("laneClipboard.changed",
			[this](const engine::Event& event)
			{
				// Copying notes or lane events replaces what the expression editor's Paste takes.
				m_expressionClipboard.clear();
				m_clipboardNotes = event.data.value("notes", int64_t{0});
				m_clipboardControllers = event.data.value("controllers", int64_t{0});
				updateNoteMenu();
			}));
		m_subscriptions.push_back(m_binding.on("rangeClipboard.changed",
			[this](const engine::Event&)
			{
				m_expressionClipboard.clear();
				askClipboard();
			}));
		// A new project empties the lane clipboard without laneClipboard.changed, and an editor outlives it.
		m_subscriptions.push_back(m_binding.on("project.reset",
			[this](const engine::Event&)
			{
				m_expressionClipboard.clear();
				askClipboard();
			}));
		askClipboard();
	}

	void KeyEditor::askClipboard()
	{
		m_binding.send("note.clipboard", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_clipboardNotes = result.value.at("notes").get<int64_t>();
				m_clipboardControllers = result.value.at("controllers").get<int64_t>();
				updateNoteMenu();
			});
	}

	// The MIDI output ports for the drum sound list's Output chooser (p. 1238), as the inspector's lists them.
	void KeyEditor::askPorts()
	{
		m_portsAsked = true;
		m_binding.send("midi.ports", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_ports = result.value;
				if (m_drum)
					show(m_project, m_view, m_read); // fills the Output choosers
			});
	}

	void KeyEditor::showSchemeColors(const Json& colors)
	{
		m_schemeColors = colors;
		const Json project = m_project;
		const Json view = m_view;
		show(project, view, m_read);
	}

	KeyEditor::~KeyEditor()
	{
		// A key held while the editor goes ends its pitch, whichever way the editor goes: closing, its window closed,
		// another editor shown instead, the lower zone's panel or an in-place editor going, or the switch between the
		// key and drum editor, which builds a key editor of its own. Sending may throw, which a destructor must not
		// pass on.
		try
		{
			sound(std::nullopt);
		}
		catch (const std::exception& error)
		{
			logging::warning("The key editor cannot end the pitch of its pressed key: {}", error.what());
		}
		if (Rml::Element* document = m_document.get())
		{
			document->RemoveEventListener(Rml::EventId::Mouseup, this);
			document->RemoveEventListener(Rml::EventId::Mouseout, this);
			document->RemoveEventListener(Rml::EventId::Keydown, this);
			document->RemoveEventListener(Rml::EventId::Keyup, this);
			document->RemoveEventListener(Rml::EventId::Mousedown, this, true);
		}
		if (Rml::Element* root = m_root.get())
			for (const Rml::EventId event : g_rootEvents)
				root->RemoveEventListener(event, this);
		// The keyboard in the track list's row outlives the editor: take the listeners off it, and leave the host to
		// the track list, which drops it with the row.
		if (Rml::Element* keys = m_keys.get())
			for (const Rml::EventId event : g_rootEvents)
				keys->RemoveEventListener(event, this);
		for (const Rml::ObserverPtr<Rml::Element>& menu : m_menus)
			if (Rml::Element* element = menu.get())
			{
				element->RemoveEventListener(Rml::EventId::Click, this);
				if (Rml::Element* parent = element->GetParentNode())
					parent->RemoveChild(element);
			}
	}

	void KeyEditor::setPlaybackPosition(std::function<int64_t()> read)
	{
		m_lanes->setPlaybackPosition(std::move(read));
	}

	void KeyEditor::setTool(KeyTool tool)
	{
		m_tool = tool;
		Rml::Element* root = m_root.get();
		if (root == nullptr)
			return;
		Rml::ElementList buttons;
		root->QuerySelectorAll(buttons, ".key-tool");
		for (Rml::Element* button : buttons)
		{
			const bool chosen = attribute(*button, "key-tool") == keyToolName(tool);
			setClass(button, "checked", chosen);
			// The chosen line tool's button opens the menu of its modes (p. 1186), the object selection tool's that
			// of its sizing modes (p. 266).
			if (chosen && tool == KeyTool::Line)
				button->SetAttribute("menu", "key-line-menu" + m_menuSuffix);
			else if (chosen && tool == KeyTool::ObjectSelection)
				button->SetAttribute("menu", "key-select-menu" + m_menuSuffix);
			else if (button->HasAttribute("menu"))
				button->RemoveAttribute("menu");
		}
		if (m_toolbox)
			m_toolbox->check(keyToolName(tool));
		// The object selection tool's sizing modes, by the attribute that gives them the state class .checked.
		for (const Rml::ObserverPtr<Rml::Element>& menu : m_menus)
			if (const Rml::Element* element = menu.get())
				for (int i = 0; i < element->GetNumChildren(); ++i)
					if (Rml::Element* item = element->GetChild(i); item->HasAttribute("sizing"))
					{
						if (attribute(*item, "sizing") == (m_stretch ? "timeStretch" : "normal"))
							item->SetAttribute("checked", "");
						else
							item->RemoveAttribute("checked");
					}
		root->SetAttribute("tool", keyToolName(tool));
		root->SetAttribute("sizing", m_stretch ? "timeStretch" : "normal");
		if (const Rml::Element* menu = m_menus.size() > 1 ? m_menus[1].get() : nullptr)
			for (int i = 0; i < menu->GetNumChildren(); ++i)
				if (Rml::Element* item = menu->GetChild(i);
					(attribute(*item, "line-mode") == m_lineMode) != item->HasAttribute("checked"))
				{
					if (item->HasAttribute("checked"))
						item->RemoveAttribute("checked");
					else
						item->SetAttribute("checked", "");
				}
		if (m_lanes)
			m_lanes->setTool(keyToolName(tool), m_lineMode);
	}

	void KeyEditor::show(const Json& project, const Json& view, uint64_t read)
	{
		m_read = read;
		// A project read sent before metronome.changed has the patterns from before it: keep those of the event.
		const Json metronome = project.value("metronome", Json::object());
		const bool clickPatternsChanged = metronome != m_project.value("metronome", Json::object());
		const std::string previousType = m_view.value("expressionType", std::string("tuning"));
		const std::vector<std::pair<uint64_t, uint64_t>> previousSelection = m_selection;
		m_project = project;
		m_view = view;
		m_parts.clear();
		m_notes.clear();
		m_hiddenExpressions.clear();
		m_expressionColors.clear();
		m_pluginExpressions.clear();
		for (const Json& each : view.value("noteExpressions", Json::array()))
		{
			PluginExpression expression;
			expression.type = each.value("type", std::string());
			if (expression.type.empty())
				continue;
			expression.name = each.value("name", std::string());
			expression.shortName = each.value("shortName", std::string());
			expression.minimum = each.value("minimum", 0.0);
			expression.maximum = each.value("maximum", 1.0);
			expression.oneShot = each.value("oneShot", false);
			m_pluginExpressions.push_back(std::move(expression));
		}
		if (!m_project.contains("tracks") || !m_view.contains("parts"))
			return;
		// A project read before the last snap.changed or nudge.changed has older settings.
		if (read > m_snapHanded)
			m_snapSettings = engine::snapSettingsFrom(m_project.value("snap", Json::object()), m_snapSettings);
		if (read > m_nudgeHanded)
			m_nudgeSettings = engine::nudgeSettingsFrom(m_project.value("nudge", Json::object()), m_nudgeSettings);
		if (clickPatternsChanged)
			takeClickPatterns(metronome);
		m_time = projectTime(m_project, m_userFramesPerSecond);
		const TimeContext& time = m_time;
		std::map<uint64_t, const Json*> tracks;
		for (const Json& track : m_project.at("tracks"))
			tracks[track.at("id").get<uint64_t>()] = &track;
		std::map<uint64_t, Json> setups; // by channel, its note expression setup
		for (const Json& channel : m_project.value("channels", Json::array()))
			if (channel.contains("noteExpression"))
				setups[channel.at("id").get<uint64_t>()] = channel.at("noteExpression");
		const Json& editable = m_view.at("editable");
		m_noteColors.clear();
		const std::string colors = m_view.value("eventColors", std::string("velocity"));
		std::map<uint64_t, const Json*> maps;
		if (const auto found = m_project.find("articulationMaps"); found != m_project.end())
			for (const Json& map : *found)
				maps[map.at("id").get<uint64_t>()] = &map;
		const std::vector<std::pair<int64_t, const Json*>> chords = chordEventsOf(m_project, time);
		for (const Json& id : m_view.at("parts"))
			for (const Json& part : m_project.at("midiParts"))
			{
				if (part.at("id") != id)
					continue;
				const auto trackId = part.at("track").get<uint64_t>();
				const Json& track = *tracks.at(trackId);
				const auto position = part.at("position").get<int64_t>();
				const Part item{id.get<uint64_t>(), trackId, ticksOf(track, position, time),
					ticksOf(track, position + part.at("length").get<int64_t>(), time),
					std::find(editable.begin(), editable.end(), id) != editable.end()};
				m_parts.push_back(item);
				noteColors(colors, part, track, item.start, time, maps, chords);
				if (const auto found = setups.find(track.value("channel", uint64_t{0})); found != setups.end())
				{
					for (const Json& type : found->second.value("hidden", Json::array()))
						m_hiddenExpressions.emplace(item.id, type.get<std::string>());
					for (const Json& color : found->second.value("colors", Json::array()))
						m_expressionColors[{item.id, color.at("type").get<std::string>()}] =
							color.at("color").get<std::string>();
				}
				for (const Json& note : part.at("notes"))
					m_notes.push_back({item.id, note.at("id").get<uint64_t>(),
						item.start + note.at("position").get<int64_t>(), note.at("length").get<int64_t>(),
						note.at("pitch").get<int>(), note.at("velocity").get<double>(),
						note.at("releaseVelocity").get<double>(), note.at("channel").get<int>(), item.editable,
						note.value("mute", false), note.value("articulations", std::vector<std::string>()),
						note.value("expressions", Json::array()),
						note.contains("lyric") ? engine::lyricTyped(engine::lyricFromJson(note.at("lyric"), "lyric"))
											   : std::string(),
						note.value("voice", -1)});
			}
		// While a selection that select() sent is unanswered, the view can be older than it, such as the editor.changed
		// of the selection before: the notes stay as the mouse selected them, so that a move right after a click moves
		// those (#1817). The view after the answer has the selection sent, or a newer one.
		if (m_selectionsOut == 0)
			m_selection = viewSelection();
		if (!m_expressionTarget.empty() && previousSelection != m_selection)
			m_expressionTarget.clear();
		if (previousSelection != m_selection || previousType != m_view.value("expressionType", std::string("tuning")))
			m_expressionSelected.clear();
		// The selected points go when the project no longer has them, such as after an undo or another client's
		// edit: the next Delete needs the notes' selection, not an empty point selection.
		{
			const std::string type = m_view.value("expressionType", std::string("tuning"));
			for (auto each = m_expressionSelected.begin(); each != m_expressionSelected.end();)
			{
				const bool found = std::any_of(m_notes.begin(), m_notes.end(),
					[&](const Note& note)
					{
						return note.part == std::get<0>(*each) && note.id == std::get<1>(*each) &&
							std::any_of(note.expressions.begin(), note.expressions.end(),
								[&](const Json& point)
								{
									return point.at("type") == type &&
										point.at("position").get<int64_t>() == std::get<2>(*each);
								});
					});
				if (found)
					++each;
				else
					each = m_expressionSelected.erase(each);
			}
		}
		if (m_rangesOut == 0)
			m_selectionRange = viewRange();
		m_baseFrom = 0;
		m_baseTo = 1;
		if (!m_parts.empty())
		{
			m_baseFrom = m_parts.front().start;
			m_baseTo = m_parts.front().end;
			for (const Part& part : m_parts)
			{
				m_baseFrom = std::min(m_baseFrom, part.start);
				m_baseTo = std::max(m_baseTo, part.end);
			}
			m_baseTo = std::max(m_baseTo, m_baseFrom + 1);
			if (bordersShown())
				m_baseTo += PartBorders::room(m_baseFrom, m_baseTo);
		}
		if (m_range)
		{
			m_baseFrom = m_range->first;
			m_baseTo = std::max(m_range->second, m_baseFrom + 1);
		}
		fitView(); // the horizontal zoom on top of the base range
		if (m_borders)
			m_borders->show(m_project, m_view, bordersShown());
		showRuler();
		showStatusLine();
		showAutoScroll();
		showLinkCursors();
		updateOrder();
		updateMarkers();
		render();
		showLanes();
		placeCursor(); // again: the lanes have the project's tempo now, which the cursor's place depends on
		// The project window is where the user works: showing another part, or a part moved or lengthened, doesn't
		// move its view. It takes the project window's stretch instead, as far as the parts allow.
		if (m_shown && !m_parts.empty())
			m_shown();
	}

	std::vector<std::pair<uint64_t, uint64_t>> KeyEditor::viewSelection() const
	{
		std::vector<std::pair<uint64_t, uint64_t>> selection;
		for (const Json& selected : m_view.value("selection", Json::array()))
			selection.emplace_back(selected.at("part").get<uint64_t>(), selected.at("note").get<uint64_t>());
		return selection;
	}

	std::optional<std::pair<int64_t, int64_t>> KeyEditor::viewRange() const
	{
		const Json& range = m_view.value("range", Json());
		if (range.is_null())
			return std::nullopt;
		return std::make_pair(range.at("start").get<int64_t>(), range.at("end").get<int64_t>());
	}

	void KeyEditor::setRange(std::optional<std::pair<int64_t, int64_t>> range)
	{
		m_selectionRange = range;
		placeRange();
		++m_rangesOut;
		Json parameters = {{"editor", m_name}};
		if (range)
			parameters["range"] = {{"start", range->first}, {"end", range->second}};
		else
			parameters["range"] = nullptr;
		m_binding.send("editor.set", std::move(parameters),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!result.ok())
					logging::warning("The key editor cannot set its range: {}", result.error);
				if (alive.expired() || --m_rangesOut != 0)
					return;
				// As select()'s answer: the view has the range the editor shows, unless the last one was refused.
				if (std::optional<std::pair<int64_t, int64_t>> shown = viewRange(); shown != m_selectionRange)
				{
					m_selectionRange = std::move(shown);
					placeRange();
				}
			});
	}

	Json KeyEditor::selectionJson() const
	{
		// The view's entries with selected attributes, usually none or a few, looked up once.
		std::map<std::pair<uint64_t, uint64_t>, const Json*> attributes;
		const Json shown = m_view.value("selection", Json::array());
		for (const Json& entry : shown)
			if (entry.contains("articulations"))
				attributes[{entry.at("part").get<uint64_t>(), entry.at("note").get<uint64_t>()}] =
					&entry.at("articulations");
		Json selection = Json::array();
		for (const auto& selected : m_selection)
		{
			selection.push_back({{"part", selected.first}, {"note", selected.second}});
			if (const auto found = attributes.find(selected); found != attributes.end())
				selection.back()["articulations"] = *found->second;
		}
		return selection;
	}

	void KeyEditor::showLanes()
	{
		Json view = m_view;
		if (m_selectionsOut > 0)
			view["selection"] = selectionJson();
		// The lanes leave out the notes of the sounds the list hides, as the note display does.
		std::vector<bool> shown;
		if (std::find(m_rowOf.begin(), m_rowOf.end(), -1) != m_rowOf.end())
			for (int pitch = 0; pitch < g_pitches; ++pitch)
				shown.push_back(listed(pitch));
		m_lanes->show(m_project, view, m_from, m_to, shown);
	}

	void KeyEditor::setTimeRange(std::optional<std::pair<int64_t, int64_t>> range, const time::TempoMap* tempo)
	{
		// The in-place editor's first show() comes before its layout: its first scroll to the notes waits for one.
		scrollToNotes();
		if (!range)
			tempo = nullptr;
		if (range == m_range && tempo == m_tempo)
			return;
		m_range = range;
		m_tempo = tempo;
		if (!m_range)
		{
			show(Json(m_project), Json(m_view)); // the parts' range again
			m_lanes->setRange(m_from, m_to);
			return;
		}
		// The in-place editor's range changes while the project window scrolls or zooms: the notes move, nothing is
		// read or built again.
		m_baseFrom = m_range->first;
		m_baseTo = std::max(m_range->second, m_baseFrom + 1);
		fitView(); // the horizontal zoom on top of the range
		placeItems();
		m_lanes->setRange(m_from, m_to, m_tempo);
		if (const Rml::Element* root = m_root.get(); root != nullptr && root->GetContext() != nullptr)
			root->GetContext()->RequestNextUpdate(0);
	}

	// The horizontal zoom (#679, reference manual p. 101), as the list editor's: the note display shows a stretch
	// m_viewLength long from m_viewStart within the base range m_baseFrom to m_baseTo, at least a sixteenth note,
	// and keeps it as the parts change. fitView computes the time axis m_from to m_to from them.
	void KeyEditor::fitView()
	{
		if (m_range)
		{
			// The in-place editor's given range is the project window's horizontal view (p. 1259): it zooms only
			// vertically, from its keyboard (p. 1261), so the zoom stays off while a range is given.
			m_from = m_baseFrom;
			m_to = m_baseTo;
			return;
		}
		const int64_t whole = m_baseTo - m_baseFrom;
		const int64_t length = m_viewLength <= 0 ? whole : std::clamp(m_viewLength, std::min(g_minView, whole), whole);
		m_from = std::clamp(m_viewStart, m_baseFrom, m_baseTo - length);
		m_to = m_from + length;
	}

	void KeyEditor::showRange(double ticks, double fraction, double length)
	{
		const int64_t whole = m_baseTo - m_baseFrom;
		m_viewLength = std::llround(
			std::clamp(length, static_cast<double>(std::min(g_minView, whole)), static_cast<double>(whole)));
		m_viewStart = std::llround(ticks - (fraction * static_cast<double>(m_viewLength)));
		if (m_viewLength >= whole)
			m_viewLength = 0; // the whole base range, also once the parts grow
		const std::pair<int64_t, int64_t> before{m_from, m_to};
		fitView();
		if (before == std::pair<int64_t, int64_t>{m_from, m_to})
			return;
		// Only the items' places and the lanes change: the notes' elements stay as they are.
		placeItems();
		m_lanes->setRange(m_from, m_to, m_tempo);
		if (!m_linking && m_viewChanged)
			m_viewChanged();
		if (Rml::Context* context = m_root ? m_root->GetContext() : nullptr)
			context->RequestNextUpdate(0);
	}

	void KeyEditor::setLinkedRange(int64_t from, int64_t to)
	{
		if (!(to > from))
			return;
		const bool linking = m_linking;
		m_linking = true;
		showRange(static_cast<double>(from), 0.0, static_cast<double>(to - from));
		m_linking = linking;
	}

	void KeyEditor::zoomStep(double ticks, double fraction, double length)
	{
		const std::pair<int64_t, int64_t> before{m_from, m_to - m_from};
		showRange(ticks, fraction, length);
		recordZoom(before);
	}

	void KeyEditor::recordZoom(const std::pair<int64_t, int64_t>& before)
	{
		if (before == std::pair<int64_t, int64_t>{m_from, m_to - m_from})
			return;
		m_zoomUndo.push_back(before);
		m_zoomRedo.clear();
	}

	void KeyEditor::zoomAround(double factor, double ticks, double fraction)
	{
		zoomStep(ticks, fraction, static_cast<double>(m_to - m_from) * factor);
	}

	bool KeyEditor::canZoom(const std::string& action) const
	{
		if (action == "undo" || action == "redo")
			return !(action == "undo" ? m_zoomUndo : m_zoomRedo).empty();
		return !m_parts.empty();
	}

	void KeyEditor::zoom(const std::string& action)
	{
		if (!canZoom(action))
			return;
		if (action == "undo" || action == "redo")
		{
			auto& from = action == "undo" ? m_zoomUndo : m_zoomRedo;
			auto& to = action == "undo" ? m_zoomRedo : m_zoomUndo;
			const std::pair<int64_t, int64_t> shown = from.back();
			from.pop_back();
			to.emplace_back(m_from, m_to - m_from);
			showRange(static_cast<double>(shown.first), 0.0, static_cast<double>(shown.second));
		}
		else if (action == "full")
		{
			zoomStep(static_cast<double>(m_baseFrom), 0.0, static_cast<double>(m_baseTo - m_baseFrom));
		}
		else
		{
			const int64_t cursor = m_lanes->cursorTicks();
			const double at = cursor >= m_from && cursor <= m_to ? static_cast<double>(cursor)
																 : static_cast<double>(m_from + m_to) / 2.0;
			zoomAround(action == "in" ? 0.5 : 2.0, at, axisFraction(at, m_from, m_to, m_tempo));
		}
	}

	bool KeyEditor::hasTool(KeyTool tool) const
	{
		return (!m_drum || drumTool(tool)) && (tool != KeyTool::Zoom || m_name.rfind("inPlace:", 0) != 0);
	}

	void KeyEditor::chooseTool(const std::string& name)
	{
		std::vector<KeyTool> tools;
		for (const auto& [tool, each] : g_tools)
			if (hasTool(tool))
				tools.push_back(tool);
		if (name == "previous" || name == "next")
		{
			const auto at = static_cast<size_t>(std::find(tools.begin(), tools.end(), m_tool) - tools.begin());
			setTool(tools.at((at + (name == "next" ? 1 : tools.size() - 1)) % tools.size()));
		}
		else if (const std::optional<KeyTool> chosen = keyToolFromName(name); chosen && hasTool(*chosen))
		{
			setTool(*chosen);
		}
	}

	bool KeyEditor::scrollToPitch(int pitch)
	{
		Rml::Element* body = m_root.get() != nullptr ? m_root.get()->QuerySelector(".key-editor-body") : nullptr;
		if (body == nullptr)
			return false;
		const float height = body->GetScrollHeight();
		const float client = body->GetClientHeight();
		if (height <= 0.0F || client <= 0.0F)
			return false;
		const float row =
			(static_cast<float>(std::max(m_rowOf.at(static_cast<size_t>(std::clamp(pitch, 0, g_pitches - 1))), 0)) +
				0.5F) /
			static_cast<float>(m_order.size()) * height;
		body->SetScrollTop(std::clamp(row - (client / 2.0F), 0.0F, std::max(height - client, 0.0F)));
		m_scrolled = true; // a pitch scrolled to is where it stays
		return true;
	}

	// The drag on the keyboard's left part (p. 1261): to the right it zooms the pitches vertically in, to the left
	// out, and up or down it scrolls the note display. The pitch row at the top of the view when the drag started
	// stays where it was, moved by as much as the mouse went.
	void KeyEditor::zoomScroll(Rml::Event& event)
	{
		Rml::Element* root = m_root.get();
		Rml::Element* body = root != nullptr ? root->QuerySelector(".key-editor-body") : nullptr;
		if (body == nullptr)
			return;
		Rml::Context* context = root->GetContext();
		const float ratio = context != nullptr ? context->GetDensityIndependentPixelRatio() : 1.0F;
		const float dx = event.GetParameter("mouse_x", 0.0F) - m_pressedX;
		const float dy = event.GetParameter("mouse_y", 0.0F) - m_pressedY;
		if (!m_zoomDrag && std::abs(dx) < g_dragThreshold * ratio && std::abs(dy) < g_dragThreshold * ratio)
			return; // still a click on a key
		m_zoomDrag = true;
		float zoom = std::clamp(m_zoomStart * std::exp2(dx / ratio / g_zoomDoubling), g_minPitchZoom, g_maxPitchZoom);
		if (std::abs(std::log2(zoom)) < g_zoomSnap)
			zoom = 1.0F; // a drag back rarely lands on 1 exactly: at 1 the rows have no height of the zoom's
		if (zoom != m_pitchZoom)
			setPitchZoom(zoom);
		body->SetScrollTop((m_scrollStart * m_pitchZoom / m_zoomStart) - dy);
		// The keyboard in the track list's row scrolls with the note display.
		if (m_keysHost && m_keys)
			m_keys.get()->SetProperty(Rml::PropertyId::Top, dp(static_cast<float>(-body->GetScrollTop() / ratio)));
		if (context != nullptr)
			context->RequestNextUpdate(0);
	}

	void KeyEditor::wheel(Rml::Event& event)
	{
		const Rml::Element* root = m_root.get();
		if (root == nullptr || m_range)
			return;
		if (withClass(event.GetTargetElement(), "key-editor-grid", root) == nullptr)
			return;
		// A horizontal wheel scrolls across without Shift; Shift turns a vertical wheel into one across. A trackpad's
		// swipe that goes more up or down than across scrolls the pitches.
		const float turned = wheelTurn(event);
		// Ctrl (Cmd) and the wheel zoom around the time under the mouse, up in (p. 101).
		if (event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0)
		{
			event.StopPropagation();
			const double ticks = at(event).first;
			zoomAround(std::pow(TimelineZoom<int64_t>::g_wheelZoom, turned), ticks,
				axisFraction(ticks, m_from, m_to, m_tempo));
			return;
		}
		if (turned == 0.0F ||
			(event.GetParameter("shift_key", 0) == 0 && turned != event.GetParameter("wheel_delta_x", 0.0F)))
			return;
		event.StopPropagation();
		const int64_t length = m_to - m_from;
		if (length >= m_baseTo - m_baseFrom)
			return;
		const double moved =
			static_cast<double>(m_from) + (static_cast<double>(turned) * g_wheelScroll * static_cast<double>(length));
		showRange(moved, 0.0, static_cast<double>(length));
	}

	void KeyEditor::dragScroll(const Rml::Event& event)
	{
		Rml::Element* root = m_root.get();
		Rml::Element* track = root != nullptr ? root->QuerySelector(".key-editor-hscroll-track") : nullptr;
		if (track == nullptr)
			return;
		const float width = track->GetBox().GetSize(Rml::BoxArea::Border).x;
		const int64_t length = m_to - m_from;
		if (width <= 0.0F || length >= m_baseTo - m_baseFrom)
			return;
		const float dx = event.GetParameter("mouse_x", 0.0F) - m_pressedX;
		const auto whole = static_cast<double>(m_baseTo - m_baseFrom);
		const int64_t from =
			m_hscrollFrom + static_cast<int64_t>(std::llround(static_cast<double>(dx) / width * whole));
		showRange(static_cast<double>(from), 0.0, static_cast<double>(length));
	}

	void KeyEditor::placeScroll()
	{
		Rml::Element* root = m_root.get();
		Rml::Element* scroll = root != nullptr ? root->QuerySelector(".key-editor-hscroll") : nullptr;
		if (scroll == nullptr)
			return;
		const int64_t whole = m_baseTo - m_baseFrom;
		const int64_t length = m_to - m_from;
		const bool off = m_range.has_value() || m_parts.empty() || whole <= 0 || length >= whole;
		setClass(scroll, "off", off);
		scroll->SetAttribute("start", std::to_string(m_from));
		scroll->SetAttribute("end", std::to_string(m_to));
		Rml::Element* thumb = scroll->QuerySelector(".key-editor-hscroll-thumb");
		if (thumb != nullptr && whole > 0)
		{
			const double width = std::clamp(static_cast<double>(length) / static_cast<double>(whole), 0.0, 1.0);
			const double left =
				std::clamp(static_cast<double>(m_from - m_baseFrom) / static_cast<double>(whole), 0.0, 1.0 - width);
			thumb->SetProperty(Rml::PropertyId::Left, percent(left * 100.0));
			thumb->SetProperty(Rml::PropertyId::Width, percent(width * 100.0));
		}
	}

	void KeyEditor::buildKeys(Rml::Element& keysElement)
	{
		keysElement.SetInnerRML(m_keysRml);
		Rml::ElementList placed;
		keysElement.QuerySelectorAll(placed, ".key-editor-key");
		for (Rml::Element* key : placed)
		{
			const auto [top, height] = keyRows(std::stoi(attribute(*key, "pitch")));
			key->SetProperty(Rml::PropertyId::Top, percent(top * 100.0 / g_pitches));
			key->SetProperty(Rml::PropertyId::Height, percent(height * 100.0 / g_pitches));
		}
	}

	void KeyEditor::setKeysHost(Rml::Element* host)
	{
		if (m_keysHost.get() == host && m_keys)
			return;
		if (Rml::Element* keys = m_keys.get())
			for (const Rml::EventId event : g_rootEvents)
				keys->RemoveEventListener(event, this);
		// The keys of this editor go out of the row it was in, if the row outlives the editor.
		if (Rml::Element* old = m_keysHost.get())
			old->SetInnerRML("");
		m_keys = nullptr;
		m_keysHost = host != nullptr ? host->GetObserverPtr() : Rml::ObserverPtr<Rml::Element>();
		m_keysPlace = {0.0, 0.0};
		if (host == nullptr)
			return;
		host->SetInnerRML("");
		const Rml::ElementPtr holder = host->GetOwnerDocument()->CreateElement("div");
		holder->SetInnerRML(R"(<div class="key-editor-keys"/>)");
		Rml::Element* keys = host->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
		buildKeys(*keys);
		for (const Rml::EventId event : g_rootEvents)
			keys->AddEventListener(event, this);
		m_keys = keys->GetObserverPtr();
		applyMousePitch();
		placeKeys(); // the keys' height and place in the row as the note display is now
	}

	void KeyEditor::setLaneHeaderHost(Rml::Element* host)
	{
		if (m_lanes)
			m_lanes->setHeaderHost(host);
	}

	void KeyEditor::placeLaneHeaders()
	{
		if (m_lanes)
			m_lanes->placeHeaders();
	}

	void KeyEditor::placeKeys()
	{
		Rml::Element* host = m_keysHost.get();
		Rml::Element* keys = m_keys.get();
		Rml::Element* root = m_root.get();
		if (host == nullptr || keys == nullptr || root == nullptr)
			return;
		Rml::Element* row = host->GetParentNode();
		Rml::Element* body = root->QuerySelector(".key-editor-body");
		if (row == nullptr || body == nullptr)
			return;
		const Rml::Context* context = root->GetContext();
		const float ratio = context != nullptr ? context->GetDensityIndependentPixelRatio() : 1.0F;
		// The keyboard is as high as the note display and starts where it does in the track's row, and scrolls with
		// it: the keys lie at the display's scroll top inside the host, which clips them to its own height.
		const float bodyY = body->GetAbsoluteOffset(Rml::BoxArea::Border).y;
		const float rowY = row->GetAbsoluteOffset(Rml::BoxArea::Border).y;
		const std::pair<double, double> place{(bodyY - rowY) / ratio, body->GetClientHeight() / ratio};
		if (place != m_keysPlace)
		{
			host->SetProperty(Rml::PropertyId::Top, dp(static_cast<float>(place.first)));
			host->SetProperty(Rml::PropertyId::Height, dp(static_cast<float>(place.second)));
			m_keysPlace = place;
		}
		// The keyboard in the track list's row has no flex line to stretch it to the rows: its height is the rows'
		// total, from their height property as it is now, so that the pitch zoom scales it; the keys in it share it
		// in percent. It scrolls with the note display, which clips the host to its own height.
		Rml::ElementList pitchRows;
		root->QuerySelectorAll(pitchRows, ".key-editor-row");
		if (!pitchRows.empty())
			if (const Rml::Property* height = pitchRows.front()->GetProperty(Rml::PropertyId::Height);
				height != nullptr && Rml::Any(height->unit & Rml::Unit::LENGTH))
			{
				const float rowDp = pitchRows.front()->ResolveLength(height->GetNumericValue()) / ratio;
				keys->SetProperty(Rml::PropertyId::Height, dp(rowDp * g_pitches));
			}
		keys->SetProperty(Rml::PropertyId::Top, dp(static_cast<float>(-body->GetScrollTop() / ratio)));
	}

	void KeyEditor::setPitchZoom(float zoom)
	{
		Rml::Element* root = m_root.get();
		if (root == nullptr || m_drum)
			return;
		// The rows' height without a zoom is the style sheet's, read past the zoom's own each time, so that a theme
		// or style change reaches a zoomed editor too (#1547). The keyboard is as high as the rows; the keys, the
		// notes and the cursor lie in percent of them, so they scale with them.
		Rml::ElementList rows;
		root->QuerySelectorAll(rows, ".key-editor-row");
		for (Rml::Element* row : rows)
			row->RemoveProperty(Rml::PropertyId::Height);
		const Rml::Property* height = rows.empty() ? nullptr : rows.front()->GetProperty(Rml::PropertyId::Height);
		if (height == nullptr || !Rml::Any(height->unit & Rml::Unit::LENGTH))
		{
			m_pitchZoom = 1.0F; // a percentage or auto: no height to scale
		}
		else
		{
			const Rml::Context* context = root->GetContext();
			const float ratio = context != nullptr ? context->GetDensityIndependentPixelRatio() : 1.0F;
			const float rowDp = rows.front()->ResolveLength(height->GetNumericValue()) / ratio;
			m_pitchZoom = zoom;
			if (zoom != 1.0F)
				for (Rml::Element* row : rows)
					row->SetProperty(Rml::PropertyId::Height, dp(rowDp * zoom));
		}
		placeExpression(); // on its note's row as high as the rows are now
	}

	void KeyEditor::place(Rml::Element& element, int64_t start, int64_t length, int pitch) const
	{
		const double left = fraction(start);
		element.SetProperty(Rml::PropertyId::Left, percent(left * 100.0));
		// The drum editor's notes are diamonds at their start (p. 1233): the style sheet sizes them.
		if (!element.IsClassSet("drum-note"))
			element.SetProperty(Rml::PropertyId::Width, percent((fraction(start + length) - left) * 100.0));
		if (pitch >= 0)
		{
			const double row = m_rowOf.at(static_cast<size_t>(pitch));
			const auto rows = static_cast<double>(m_order.size());
			element.SetProperty(Rml::PropertyId::Top, percent(row * 100.0 / rows));
			if (!element.IsClassSet("drum-note"))
				element.SetProperty(Rml::PropertyId::Height, percent(100.0 / rows));
		}
	}

	// The colors of a part's notes for the Event Colors menu (pp. 1133-1134, 1269): velocity, pitch and channel, the
	// color ui.eventColors gives each note's velocity range of 16, pitch class or channel; part, the part's own color
	// or else its track's; gridMatch, the color ui.eventColors gives the note's grid position, the cell within its
	// bar when it starts on the quantize grid, or the palette's last color when it starts off it, so that notes that
	// don't start at the same grid position differ (p. 1133); soundSlot, the color of the slot of its track's
	// articulation map that each note plays; voice, the color ui.eventColors gives the note's assigned voice (none
	// keeps the style sheets' color); scaleChords, the color ui.eventColors gives whether the note matches the chord
	// event playing at its start, its scale, both or neither (pp. 1205-1207).
	void KeyEditor::noteColors(const std::string& colors, const Json& part, const Json& track, int64_t partStart,
		const TimeContext& time, const std::map<uint64_t, const Json*>& maps,
		const std::vector<std::pair<int64_t, const Json*>>& chords)
	{
		const auto id = part.at("id").get<uint64_t>();
		if (const auto scheme = m_schemeColors.find(colors); scheme != m_schemeColors.end())
		{
			const int64_t grid = colors == "gridMatch" ? quantizeGrid() : 0;
			for (const Json& note : part.at("notes"))
			{
				auto index = note.at("channel").get<size_t>();
				if (colors == "velocity")
				{
					index = static_cast<size_t>(std::lround(note.at("velocity").get<double>() * g_maxVelocity)) / 16;
				}
				else if (colors == "pitch")
				{
					index = note.at("pitch").get<size_t>() % 12;
				}
				else if (colors == "gridMatch" && grid > 0 && scheme->size() >= 2)
				{
					const int64_t start = partStart + note.at("position").get<int64_t>();
					const auto cell = gridMatchCell(start, grid, time, static_cast<int64_t>(scheme->size()) - 1);
					index = cell.has_value() ? static_cast<size_t>(*cell) : static_cast<size_t>(scheme->size() - 1);
				}
				else if (colors == "voice")
				{
					const int voice = note.value("voice", -1);
					if (voice < 0)
						continue; // no voice assigned: the style sheets' color
					index = static_cast<size_t>(voice);
				}
				else if (colors == "scaleChords")
				{
					const int64_t start = partStart + note.at("position").get<int64_t>();
					index = scaleChordsIndex(note.at("pitch").get<int>(), start, chords);
				}
				if (index < scheme->size())
					m_noteColors[{id, note.at("id").get<uint64_t>()}] = scheme->at(index).get<std::string>();
			}
			return;
		}
		if (colors == "part")
		{
			Json own = part.value("color", Json());
			if (!own.is_string())
				own = track.value("color", Json());
			if (!own.is_string() || own.get<std::string>().empty())
				return;
			for (const Json& note : part.at("notes"))
				m_noteColors[{id, note.at("id").get<uint64_t>()}] = own.get<std::string>();
			return;
		}
		const auto map = maps.find(track.value("articulationMap", uint64_t{0}));
		if (colors != "soundSlot" || map == maps.end())
			return;
		const Json& slots = map->second->at("slots");
		for (const auto& [note, slot] : engine::midi::soundSlots(*map->second, part))
			if (slot < slots.size() && !slots.at(slot).value("color", std::string()).empty())
				m_noteColors[{id, note}] = slots.at(slot).at("color").get<std::string>();
	}

	void KeyEditor::openColorsSetup()
	{
		const Rml::Element* root = m_root.get();
		if (root == nullptr || root->GetContext() == nullptr)
			return;
		const std::string path = std::filesystem::u8path(root->GetOwnerDocument()->GetSourceURL())
									 .replace_filename("event-colors.rml")
									 .generic_u8string();
		Rml::ElementDocument* dialog = root->GetContext()->LoadDocument(path);
		if (dialog == nullptr)
		{
			logging::warning("The key editor can't open the dialog {}", path);
			return;
		}
		dialog->SetAttribute("scheme", m_view.value("eventColors", std::string("velocity")));
		dialog->Show(Rml::ModalFlag::Modal);
	}

	// The parts by track, a row per track in the editor's order (the reference's track display, p. 1154): each part
	// at its time, .active and .editable as MidiEditor's view says.
	std::string KeyEditor::partsRml() const
	{
		std::string rml;
		std::vector<uint64_t> tracks;
		for (const Part& part : m_parts)
			if (std::find(tracks.begin(), tracks.end(), part.track) == tracks.end())
				tracks.push_back(part.track);
		std::map<uint64_t, std::string> names;
		for (const Json& part : m_project.at("midiParts"))
			names[part.at("id").get<uint64_t>()] = part.at("name").get<std::string>();
		for (const uint64_t track : tracks)
		{
			rml += R"(<div class="editor-part-row" track=")" + std::to_string(track) + R"(">)";
			for (const Part& part : m_parts)
				if (part.track == track)
					rml += R"(<div class="editor-part)" +
						std::string(Json(part.id) == m_view.at("activePart") ? " active" : "") +
						(part.editable ? " editable" : "") + R"(" part=")" + std::to_string(part.id) + R"(">)" +
						Rml::StringUtilities::EncodeRml(names[part.id]) + "</div>";
			rml += "</div>";
		}
		return rml;
	}

	void KeyEditor::render()
	{
		Rml::Element* root = m_root.get();
		if (root == nullptr)
			return;
		setInner(root->QuerySelector(".editor-parts"), partsRml());

		// The selection only changes classes, so that a press that selects keeps the element under the mouse.
		// Show Note Expression Data (p. 1303): the notes' expression over them.
		// Not in the drum editor, which has neither its button nor the expression editor (#1671).
		const bool expression = !m_drum && m_view.value("showExpression", false);
		// The lines take the ticks per pixel of the last layout, which the window's next one may change: lines that
		// no layout has kept yet are built for every other ticks per pixel (refitLines).
		const int64_t ticks = ticksPerPixel();
		m_linesKept = m_linesKept && expression;
		if (m_linesKept ? linesOff(ticks, m_linesPixel) : ticks != m_linesPixel)
		{
			m_linesPixel = ticks;
			m_linesKept = false;
		}
		const int64_t pixel = m_linesPixel;
		std::string rml;
		for (const Note& note : m_notes)
		{
			if (!listed(note.pitch))
				continue;
			rml += R"(<div class="key-note)" + std::string(diamonds() ? " drum-note" : "") +
				(note.editable ? "" : " inactive") + (note.mute ? " muted" : "") + R"(" part=")" +
				std::to_string(note.part) + R"(" note=")" + std::to_string(note.id) + R"(">)";
			if (!note.lyric.empty()) // the syllable (#1860)
				rml += R"(<span class="key-note-lyric">)" + Rml::StringUtilities::EncodeRml(note.lyric) + "</span>";
			if (expression)
			{
				// Scan the points only for kinds this note uses, while keeping the expressions' drawing order.
				std::set<std::string> used;
				for (const Json& point : note.expressions)
					used.insert(point.at("type").get<std::string>());
				std::vector<std::string> order;
				for (const char* type : engine::g_pointExpressionNames)
					if (used.count(type) != 0)
						order.emplace_back(type);
				for (const PluginExpression& each : m_pluginExpressions)
					if (used.count(each.type) != 0)
						order.push_back(each.type);
				for (const std::string& type : used)
					if (std::find(order.begin(), order.end(), type) == order.end())
						order.emplace_back(type);
				for (const std::string& type : order)
					if (!expressionHidden(note.part, type))
						rml += stepsRml(note.expressions, type, 0, note.length, note.length, pixel,
							expressionColor(note.part, type));
			}
			rml += "</div>";
		}
		// Compared with what was set last: the element's own RML has the classes set since.
		Rml::Element* notes = root->QuerySelector(".key-editor-notes");
		if (notes != nullptr && rml != m_notesRml)
		{
			notes->SetInnerRML(rml);
			m_notesRml = rml;
		}
		// Show Part Borders grays out the notes of all parts but the active one (p. 1143).
		const uint64_t activePart = bordersShown() ? m_view.value("activePart", uint64_t{0}) : 0;
		if (notes != nullptr)
			for (int i = 0; i < notes->GetNumChildren(); ++i)
				if (const Note* found = noteOf(notes->GetChild(i)))
				{
					Rml::Element* shown = notes->GetChild(i);
					const bool otherPart = activePart != 0 && found->part != activePart;
					setClass(shown, "selected", selected(*found));
					setClass(shown, "other-part", otherPart);
					// Selected, inactive and muted notes and those of the other parts keep the style sheets' look.
					const auto color = m_noteColors.find({found->part, found->id});
					const std::string wanted =
						color == m_noteColors.end() || selected(*found) || !found->editable || found->mute || otherPart
						? ""
						: color->second;
					if (attribute(*shown, "color") == wanted)
						continue;
					if (wanted.empty())
					{
						shown->RemoveAttribute("color");
						shown->RemoveProperty(Rml::PropertyId::BackgroundColor);
					}
					else
					{
						shown->SetAttribute("color", wanted);
						shown->SetProperty("background-color", wanted); // the note's event color, user data
					}
				}
		placeItems();

		if (m_drum)
		{
			if (!m_portsAsked)
				askPorts();
			renderDrumMap();
		}
		// The keys of selected notes are lit (p. 1204), and the drum sounds of selected notes.
		Rml::ElementList keys;
		root->QuerySelectorAll(keys, ".key-editor-key");
		std::vector<bool> lit(g_pitches, false);
		for (const Note* note : selectedNotes())
			lit[static_cast<size_t>(shownPitch(*note))] = true;
		for (Rml::Element* key : keys)
			setClass(key, "selected", lit[static_cast<size_t>(std::stoi(attribute(*key, "pitch")))]);
		applyMousePitch();

		Rml::ElementList inputs;
		root->QuerySelectorAll(inputs, ".key-input");
		// Solo Instrument requires a drum map (p. 1223).
		const bool soloable = !m_drum || activeMap() != nullptr;
		for (Rml::Element* button : inputs)
		{
			const std::string setting = attribute(*button, "setting");
			const bool enabled = setting != "soloInstrument" || soloable;
			bool checked = m_view.value(setting, false);
			if (setting == "expressionOneShot")
				checked = checked || oneShotOnly();
			setClass(button, "checked", enabled && checked);
			if (enabled == button->HasAttribute("disabled"))
			{
				if (enabled)
					button->RemoveAttribute("disabled");
				else
					button->SetAttribute("disabled", "");
			}
		}
		showTrackLoop(*root, m_view, m_project, projectTime(m_project, m_userFramesPerSecond));
		const std::string length = m_view.value("lengthQuantize", std::string("link"));
		const char* lengthId = lengthLabelId(length);
		setInner(root->QuerySelector("#key-length-quantize"),
			Rml::StringUtilities::EncodeRml(lengthId != nullptr ? m_strings.text(lengthId) : length));
		if (Rml::Element* menu = m_menus.front().get())
		{
			Rml::ElementList items;
			menu->QuerySelectorAll(items, "menuitem");
			for (Rml::Element* item : items)
				if ((attribute(*item, "length") == length) != item->HasAttribute("checked"))
				{
					if (item->HasAttribute("checked"))
						item->RemoveAttribute("checked");
					else
						item->SetAttribute("checked", "");
				}
		}
		if (Rml::Element* menu = m_drum && m_menus.size() > 4 ? m_menus[4].get() : nullptr)
		{
			Rml::ElementList items;
			menu->QuerySelectorAll(items, "menuitem[setting]");
			for (Rml::Element* item : items)
				if (m_view.value(attribute(*item, "setting"), false) != item->HasAttribute("checked"))
				{
					if (item->HasAttribute("checked"))
						item->RemoveAttribute("checked");
					else
						item->SetAttribute("checked", "");
				}
		}
		const std::string visibleSounds = m_view.value("visibleSounds", std::string("all"));
		// Show Drum Sounds in Use by Instrument only for an instrument that can tell (p. 1234).
		if (Rml::Element* menu = m_drum && m_menus.size() > 4 ? m_menus[4].get() : nullptr)
			if (Rml::Element* item = menu->QuerySelector("menuitem[visible-sounds=inUse]"))
			{
				const bool tells = m_view.contains("soundsInUse") && m_view.at("soundsInUse").is_array();
				if (tells == item->HasAttribute("disabled"))
				{
					if (tells)
						item->RemoveAttribute("disabled");
					else
						item->SetAttribute("disabled", "");
				}
			}
		const std::string nameList = activeTrack().value("nameList", std::string("none"));
		const char* listNameId = "keyEditor.noNames";
		if (nameList == "gm")
			listNameId = "keyEditor.gmDefault";
		else if (nameList == "pads")
			listNameId = "keyEditor.padNames";
		else if (nameList == "device")
			listNameId = "keyEditor.deviceNames";
		setInner(root->QuerySelector("#drum-names"), Rml::StringUtilities::EncodeRml(m_strings.text(listNameId)));
		for (const auto& [index, selector, on] :
			{std::make_tuple(size_t{4}, "menuitem[visible-sounds=withEvents]", visibleSounds == "withEvents"),
				std::make_tuple(size_t{4}, "menuitem[visible-sounds=inUse]", visibleSounds == "inUse"),
				std::make_tuple(size_t{6}, "menuitem[name-list=none]", nameList == "none"),
				std::make_tuple(size_t{6}, "menuitem[name-list=gm]", nameList == "gm"),
				std::make_tuple(size_t{6}, "menuitem[name-list=pads]", nameList == "pads"),
				std::make_tuple(size_t{6}, "menuitem[name-list=device]", nameList == "device")})
			if (Rml::Element* menu = m_drum && m_menus.size() > index ? m_menus[index].get() : nullptr)
				if (Rml::Element* item = menu->QuerySelector(selector);
					item != nullptr && on != item->HasAttribute("checked"))
				{
					if (on)
						item->SetAttribute("checked", "");
					else
						item->RemoveAttribute("checked");
				}
		// The key editor names its keys as the active track's drum sounds (p. 1239).
		// Only when they change: a render doesn't go through the 128 keys.
		if (const auto viewNames = m_view.find("soundNames");
			!m_drum && viewNames != m_view.end() && *viewNames != m_keyNames)
		{
			m_keyNames = *viewNames;
			Rml::ElementList named;
			root->QuerySelectorAll(named, ".key-editor-key");
			bool any = false;
			const std::vector<std::string> names = soundNames();
			for (Rml::Element* key : named)
			{
				const int pitch = std::stoi(attribute(*key, "pitch"));
				const std::string& name = names.at(static_cast<size_t>(pitch));
				any = any || !name.empty();
				std::string label = name; // without a name the C keys' (p. 1204)
				if (label.empty() && pitch % 12 == 0)
					label = engine::midi::pitchName(pitch);
				if (attribute(*key, "title") != name)
				{
					key->SetAttribute("title", name);
					key->SetInnerRML(Rml::StringUtilities::EncodeRml(label));
				}
			}
			// On the root, so that the style sheets give the keyboard, the parts' margin and the lanes' header one
			// width.
			setClass(root, "named-keys", any);
		}
		const std::string colors = m_view.value("eventColors", std::string("velocity"));
		for (const Rml::ObserverPtr<Rml::Element>& menu : m_menus)
			if (Rml::Element* element = menu.get())
			{
				// Part and Sound Slot have no setup (p. 1134).
				if (Rml::Element* setup = element->QuerySelector("menuitem[event-colors-setup]");
					setup != nullptr && (colors == "part" || colors == "soundSlot") != setup->HasAttribute("disabled"))
				{
					if (setup->HasAttribute("disabled"))
						setup->RemoveAttribute("disabled");
					else
						setup->SetAttribute("disabled", "");
				}
				Rml::ElementList items;
				element->QuerySelectorAll(items, "menuitem[solo-mode]");
				for (Rml::Element* item : items)
				{
					if (attribute(*item, "solo-mode") == m_view.value("soloEditorMode", std::string("allParts")))
						item->SetAttribute("checked", "");
					else
						item->RemoveAttribute("checked");
				}
				items.clear();
				element->QuerySelectorAll(items, "menuitem[event-colors]");
				for (Rml::Element* item : items)
				{
					const bool chosen = attribute(*item, "event-colors") == colors;
					if (chosen)
						setInner(root->QuerySelector("#key-event-colors"), item->GetInnerRML());
					if (chosen != item->HasAttribute("checked"))
					{
						if (chosen)
							item->SetAttribute("checked", "");
						else
							item->RemoveAttribute("checked");
					}
				}
			}
		// The drum editor's grid type (p. 1227).
		const std::string gridType = m_view.value("gridType", std::string("quantize"));
		const char* gridLabelId = "gridType.quantize";
		if (gridType == "drumMap")
			gridLabelId = "keyEditor.drumMapSnap";
		else if (gridType == "zoom")
			gridLabelId = "gridType.adaptToZoom";
		setInner(root->QuerySelector("#drum-grid-type"), Rml::StringUtilities::EncodeRml(m_strings.text(gridLabelId)));
		if (Rml::Element* menu = m_drum && m_menus.size() > 5 ? m_menus[5].get() : nullptr)
		{
			Rml::ElementList items;
			menu->QuerySelectorAll(items, "menuitem");
			for (Rml::Element* item : items)
				if ((attribute(*item, "grid-type") == gridType) != item->HasAttribute("checked"))
				{
					if (item->HasAttribute("checked"))
						item->RemoveAttribute("checked");
					else
						item->SetAttribute("checked", "");
				}
		}
		if (Rml::Element* velocity = root->QuerySelector("#key-insert-velocity"))
		{
			const std::string value =
				std::to_string(std::lround(m_view.value("insertVelocity", 100.0 / g_maxVelocity) * g_maxVelocity));
			if (attribute(*velocity, "value") != value)
				velocity->SetAttribute("value", value);
		}
		if (Rml::Element* cursor = root->QuerySelector(".key-editor-step-cursor"))
			setClass(cursor, "off", !m_view.value("stepInput", false));
		renderInfo();
		renderExpression();
		scrollToNotes();
		if (Rml::Context* context = root->GetContext())
			context->RequestNextUpdate(0);
	}

	void KeyEditor::scrollToNotes()
	{
		if (m_scrolled)
			return;
		// The middle of the rows of the notes the list shows (in the key editor, of their pitches).
		int low = g_pitches;
		int high = -1;
		for (const Note& note : m_notes)
			if (const int row = m_rowOf.at(static_cast<size_t>(shownPitch(note))); row >= 0)
			{
				low = std::min(low, row);
				high = std::max(high, row);
			}
		m_scrolled = scrollToPitch(high < 0 ? 60 : m_order.at(static_cast<size_t>((low + high + 1) / 2)));
	}

	void KeyEditor::placeItems()
	{
		Rml::Element* root = m_root.get();
		if (root == nullptr)
			return;
		if (refitLines(false)) // which places the items
			return;
		Rml::ElementList shown;
		root->QuerySelectorAll(shown, ".editor-part");
		for (Rml::Element* element : shown)
			for (const Part& part : m_parts)
				if (part.id == idAttribute(*element, "part"))
					place(*element, part.start, part.end - part.start, -1);
		// The notes' elements are in m_notes' order (render), and a note being drawn or the line tool's after them
		// (press).
		if (const Rml::Element* notes = root->QuerySelector(".key-editor-notes"))
		{
			const Rml::Element* drawn = m_drawn.get();
			size_t next = 0;
			for (int i = 0; i < notes->GetNumChildren(); ++i)
			{
				Rml::Element& child = *notes->GetChild(i);
				if (&child == drawn)
				{
					place(child, m_draw.start, m_draw.length, m_draw.pitch);
				}
				else if (!child.IsClassSet("drawing")) // the line tool's notes, which placeLine places
				{
					while (next < m_notes.size() && !listed(m_notes[next].pitch))
						++next; // without an element (render)
					if (next < m_notes.size())
					{
						place(child, m_notes[next].start, m_notes[next].length, shownPitch(m_notes[next]));
						++next;
					}
				}
			}
		}
		if (Rml::Element* cursor = root->QuerySelector(".key-editor-step-cursor");
			cursor != nullptr && m_view.value("stepInput", false))
			place(*cursor, m_view.value("stepPosition", int64_t{0}), 0, -1);
		placeDragged(); // a move or resize going on keeps its notes where the mouse took them
		placeLine();
		placeExpression();
		placeRange();
		placeGrid();
		placeMarkers();
		placeScroll();
		placeRuler();
		placeCursor();
	}

	// The marker lines (#2727): the positions of the markers that ui.markerLines shows, from the project, as project
	// ticks, which the note display and the controller lanes put lines at. Without the project there are none yet.
	void KeyEditor::updateMarkers()
	{
		m_markerTicks.clear();
		if (m_project.contains("markers") && m_project.contains("tracks"))
		{
			const ProjectMarkers markers = readMarkers(m_project, m_userFramesPerSecond);
			for (const double seconds : markerLineTimes(markers, m_markerMode))
				m_markerTicks.push_back(markers.time.tempo.toTicks(seconds));
		}
		if (m_lanes)
			m_lanes->setMarkers(m_markerTicks);
		if (m_to > m_from)
			placeMarkers();
	}

	void KeyEditor::placeMarkers()
	{
		Rml::Element* layer =
			m_root.get() != nullptr ? m_root.get()->QuerySelector(".key-editor-marker-lines") : nullptr;
		if (layer == nullptr)
			return;
		const auto wanted = static_cast<int>(m_markerTicks.size());
		while (layer->GetNumChildren() < wanted)
		{
			Rml::ElementPtr line = layer->GetOwnerDocument()->CreateElement("div");
			line->SetClassNames("key-editor-marker-line");
			layer->AppendChild(std::move(line));
		}
		while (layer->GetNumChildren() > wanted)
			layer->RemoveChild(layer->GetChild(layer->GetNumChildren() - 1));
		for (int i = 0; i < wanted; ++i)
		{
			const double left = fraction(m_markerTicks[static_cast<size_t>(i)]);
			// Lines outside the time axis, of the in-place editor's range or a zoomed note display, don't show.
			setClass(layer->GetChild(i), "off", left < 0.0 || left > 1.0);
			layer->GetChild(i)->SetProperty(Rml::PropertyId::Left, percent(left * 100.0));
		}
	}

	bool KeyEditor::fitLines(const Rml::Context& updated)
	{
		const Rml::Element* root = m_root.get();
		if (root == nullptr || root->GetContext() != &updated)
			return false;
		// The first scroll, if show() came before the layout and nothing has rendered the editor again since.
		const bool unscrolled = !m_scrolled;
		scrollToNotes();
		const bool refit = refitLines(true);
		// The expression editor's anchor comes from the grid's width (placeExpression), which a resize changes without
		// a render: placed again for it, so that it stays inside the note display (#1746).
		bool placed = false;
		if (const Rml::Element* editor =
				m_expressionOpen ? m_root.get()->QuerySelector(".key-expression-editor") : nullptr;
			editor != nullptr && editor->GetParentNode() != nullptr)
		{
			const float wide = editor->GetParentNode()->GetBox().GetSize(Rml::BoxArea::Border).x;
			placed = wide != m_expressionWide;
			m_expressionWide = wide;
			if (placed)
				placeExpression();
		}
		// The status line gives way in an editor that is as low, so that the note display keeps its row of notes; it
		// judges before the ruler, which takes the line's 20 dp into account where it shows (fitStatusLine, fitRuler).
		const bool status = fitStatusLine();
		const bool ruler = fitRuler();
		// The lane list that the divider sized, to what an editor made lower leaves the note display's minimum (#2749).
		const bool lanes = m_lanes && m_lanes->fit();
		// The grid's lines keep a distance in dp: placed again for a display of another width.
		const bool grid = gridWidth() != m_gridWidth;
		if (grid)
		{
			placeGrid();
			m_lanes->setRange(m_from, m_to, m_tempo);
		}
		return refit || placed || ruler || status || lanes || grid || (unscrolled && m_scrolled);
	}

	bool KeyEditor::linesShown() const
	{
		return m_expressionOpen || (!m_drum && m_view.value("showExpression", false));
	}

	bool KeyEditor::refitLines(bool laidOut)
	{
		// The expression lines join the steps narrower than a pixel: built again when a pixel has other ticks, as the
		// in-place editor's range has after its first layout and as the project window zooms (#1671). Not during a
		// gesture, whose elements a rebuild would free; the next placement after it catches up.
		if (m_root.get() == nullptr || m_gesture != Gesture::None || !linesShown())
			return false;
		// Lines that the window's update laid out with the ticks they were built for are built again only when a pixel
		// has a quarter more or fewer: a scroll across a tempo change changes the in-place editor's ticks per pixel a
		// little on nearly every frame (#1716). The notes' lines before that for any other ticks: render() builds them
		// for the box of the last layout, which need not be the window's. Docking::attach lays the editor window out
		// before the left zone has its size, with the notes about a tenth wider, and lines built for that box stayed
		// (#1768).
		const bool lines = !m_drum && m_view.value("showExpression", false); // not only the expression editor's
		const int64_t ticks = ticksPerPixel();
		const bool off = (m_linesKept || !lines) ? linesOff(ticks, m_linesPixel) : ticks != m_linesPixel;
		if (off)
			render();
		m_linesKept = lines && (m_linesKept || (laidOut && ticks > 0));
		return off;
	}

	void KeyEditor::placeExpression()
	{
		Rml::Element* root = m_root.get();
		Rml::Element* editor = root != nullptr ? root->QuerySelector(".key-expression-editor") : nullptr;
		const std::vector<const Note*> selection = expressionNotes();
		if (editor == nullptr || !m_expressionOpen || selection.empty())
			return;
		const auto [from, to] = expressionSpan();
		place(*editor, from, to - from, -1);
		// On notes narrower than its button the style sheet widens it: where it would then end past the note display's
		// right edge, it grows to the left from their end, so that it stays inside the note display there too (#1713).
		// Anywhere else it starts at the notes, so that it keeps still as an in-place editor's range scrolls (#1746).
		Rml::Element* grid = editor->GetParentNode();
		const double wide = grid != nullptr ? grid->GetBox().GetSize(Rml::BoxArea::Border).x : 0.0;
		m_expressionWide = static_cast<float>(wide);
		const double least = Rml::ResolveValue(editor->GetComputedValues().min_width(), static_cast<float>(wide));
		if (wide > 0.0 && (fraction(from) * wide) + std::max((fraction(to) - fraction(from)) * wide, least) > wide)
		{
			editor->RemoveProperty(Rml::PropertyId::Left);
			editor->SetProperty(Rml::PropertyId::Right, percent((1.0 - fraction(to)) * 100.0));
		}
		else
		{
			editor->RemoveProperty(Rml::PropertyId::Right);
		}
		// Centered on the row of the note double-clicked, else the first selected one, and inside the note display:
		// the editor's height from the style sheet, which it has while it is closed too.
		const Note* centered = selection.front();
		for (const Note* each : selection)
			if (std::make_pair(each->part, each->id) == m_expressionNote)
				centered = each;
		const double row = m_rowOf.at(static_cast<size_t>(shownPitch(*centered)));
		double height = grid != nullptr ? grid->GetBox().GetSize(Rml::BoxArea::Border).y : 0.0;
		// The rows' height as the pitch zoom sets it, which the layout has not caught up with yet (setPitchZoom).
		if (Rml::Element* first = grid != nullptr ? grid->QuerySelector(".key-editor-row") : nullptr)
			if (const Rml::Property* rowHeight = first->GetProperty(Rml::PropertyId::Height);
				rowHeight != nullptr && Rml::Any(rowHeight->unit & Rml::Unit::LENGTH))
				height = first->ResolveLength(rowHeight->GetNumericValue()) * g_pitches;
		const Rml::Style::Height own = editor->GetComputedValues().height();
		double top = row * 100.0 / g_pitches;
		if (height > 0.0 && own.type == Rml::Style::Height::Length)
			top = std::clamp(
					  ((row + 0.5) * height / g_pitches) - (own.value / 2.0), 0.0, std::max(height - own.value, 0.0)) *
				100.0 / height;
		editor->SetProperty(Rml::PropertyId::Top, percent(top));
	}

	double KeyEditor::fraction(int64_t ticks) const
	{
		return axisFraction(static_cast<double>(ticks), m_from, m_to, m_tempo);
	}

	int64_t KeyEditor::ticksPerPixel() const
	{
		Rml::Element* notes = m_root.get() != nullptr ? m_root.get()->QuerySelector(".key-editor-notes") : nullptr;
		const float width = notes != nullptr ? notes->GetBox().GetSize(Rml::BoxArea::Border).x : 0.0F;
		return width > 0.0F ? static_cast<int64_t>(static_cast<double>(m_to - m_from) / width) : 0;
	}

	std::string KeyEditor::expressionLabel(const std::string& type) const
	{
		const auto index = static_cast<size_t>(
			std::find(engine::g_pointExpressionNames.begin(), engine::g_pointExpressionNames.end(), type) -
			engine::g_pointExpressionNames.begin());
		if (index < engine::g_pointExpressionNames.size())
			return knownExpressionLabel(m_strings, index);
		for (const PluginExpression& each : m_pluginExpressions)
			if (each.type == type)
			{
				if (!each.name.empty())
					return each.name;
				if (!each.shortName.empty())
					return each.shortName;
				return type;
			}
		return type;
	}

	std::pair<double, double> KeyEditor::expressionRange(const std::string& type) const
	{
		if (type == "volume")
			return {0.0, 4.0};
		if (type == "tuning")
			return {-48.0, 48.0};
		for (const PluginExpression& each : m_pluginExpressions)
			if (each.type == type)
				return {each.minimum, each.maximum};
		return {0.0, 1.0};
	}

	std::string KeyEditor::stepsRml(const Json& points, const std::string& type, int64_t offset, int64_t span,
		int64_t length, int64_t minimum, const std::string& color, const std::set<int64_t>* selected) const
	{
		const auto [low, high] = expressionRange(type);
		const auto percentOf = [span](int64_t ticks)
		{
			return std::to_string(static_cast<double>(ticks) * 100.0 / static_cast<double>(std::max<int64_t>(span, 1)));
		};
		std::vector<std::pair<int64_t, double>> steps; // the type's points: where they start, their values
		for (const Json& point : points)
			if (point.at("type") == type)
				steps.emplace_back(
					std::max<int64_t>(point.at("position").get<int64_t>(), 0), point.at("value").get<double>());
		std::string rml;
		for (size_t i = 0; i < steps.size();)
		{
			// A step narrower than the minimum joins the next ones until it is as wide, at the last one's value: a
			// recorded note has a point every few milliseconds (#1671), and of points at one position the last plays.
			const int64_t start = steps[i].first;
			size_t next = i + 1;
			while (next < steps.size() && steps[next].first < start + std::max<int64_t>(minimum, 1))
				++next;
			const int64_t end = std::min(next < steps.size() ? steps[next].first : length, length);
			const double value = std::clamp((steps[next - 1].second - low) / (high - low), 0.0, 1.0);
			i = next;
			if (start >= end)
				continue;
			rml += std::string(R"(<div class="key-expression-step)") +
				(selected != nullptr && selected->count(start) != 0 ? " selected" : "") + R"(" style="left: )" +
				percentOf(offset + start) + "%; width: " + percentOf(end - start) +
				"%; top: " + std::to_string((1.0 - value) * 100.0) + "%;" +
				// The expression's Parameter Color (#2120), user data; without one the theme's.
				(color.empty() ? "" : " background-color: " + color + ";") + R"("/>)";
		}
		return rml;
	}

	std::pair<int64_t, int64_t> KeyEditor::expressionSpan() const
	{
		const std::vector<const Note*> notes = expressionNotes();
		if (notes.empty())
			return {0, 1};
		int64_t from = notes.front()->start;
		int64_t to = from + 1;
		for (const Note* note : notes)
		{
			from = std::min(from, note->start);
			to = std::max(to, note->start + note->length);
		}
		return {from, to};
	}

	bool KeyEditor::expressionHidden(uint64_t part, const std::string& type) const
	{
		return m_hiddenExpressions.count({part, type}) != 0;
	}

	std::string KeyEditor::expressionColor(uint64_t part, const std::string& type) const
	{
		const auto found = m_expressionColors.find({part, type});
		return found != m_expressionColors.end() ? found->second : std::string();
	}

	void KeyEditor::renderExpression()
	{
		Rml::Element* root = m_root.get();
		Rml::Element* editor = root != nullptr ? root->QuerySelector(".key-expression-editor") : nullptr;
		if (editor == nullptr)
			return;
		const std::vector<const Note*> notes = expressionNotes();
		m_expressionOpen = m_expressionOpen && !notes.empty(); // it edits the selected notes
		if (!m_expressionOpen)
		{
			m_expressionTarget.clear();
			m_expressionSelected.clear();
		}
		setClass(editor, "off", !m_expressionOpen);
		const std::string type = m_view.value("expressionType", std::string("tuning"));
		// A plugin's name is user data; a common expression's is translated.
		const auto showType = [&](const std::string& text, bool user)
		{
			Rml::Element* label = editor->QuerySelector(".key-expression-type");
			if (label == nullptr)
				return;
			setInner(label, Rml::StringUtilities::EncodeRml(text));
			if (user)
				label->SetAttribute("data-i18n-user", "");
			else
				label->RemoveAttribute("data-i18n-user");
		};
		// Parameter Selection lists the expressions the selected notes have points of, those their tracks' setups
		// don't hide (p. 1309, #2120) and the one the editor edits.
		std::string items;
		for (size_t i = 0; i < engine::g_pointExpressionNames.size(); ++i)
		{
			const std::string name = engine::g_pointExpressionNames[i];
			if (type == name)
				showType(knownExpressionLabel(m_strings, i), false);
			const bool listed = name == type ||
				std::any_of(notes.begin(), notes.end(),
					[&](const Note* note)
					{
						return !expressionHidden(note->part, name) ||
							std::any_of(note->expressions.begin(), note->expressions.end(),
								[&](const Json& point) { return point.at("type") == name; });
					});
			if (listed)
				items += R"(<menuitem type="toggle" expression-type=")" + name + R"(">)" +
					Rml::StringUtilities::EncodeRml(knownExpressionLabel(m_strings, i)) + "</menuitem>";
		}
		// A plugin instrument's own expressions (#1516), shown while notes are selected and always the one edited.
		std::set<std::string> listedPlugins;
		for (const PluginExpression& each : m_pluginExpressions)
		{
			if (type == each.type)
				showType(expressionLabel(each.type), true);
			if (each.type == type || !notes.empty())
			{
				items += R"(<menuitem type="toggle" data-i18n-user="" expression-type=")" + each.type + R"(">)" +
					Rml::StringUtilities::EncodeRml(expressionLabel(each.type)) + "</menuitem>";
				listedPlugins.insert(each.type);
			}
		}
		// Plugin expressions the selected notes have points of that the instrument no longer lists, and the edited
		// one when nothing lists it.
		std::set<std::string> unlisted;
		const bool knownType = std::find(engine::g_pointExpressionNames.begin(), engine::g_pointExpressionNames.end(),
								   type) != engine::g_pointExpressionNames.end();
		if (!knownType && listedPlugins.count(type) == 0)
			unlisted.insert(type);
		for (const Note* note : notes)
			for (const Json& point : note->expressions)
			{
				const std::string pointType = point.at("type").get<std::string>();
				const bool known =
					std::find(engine::g_pointExpressionNames.begin(), engine::g_pointExpressionNames.end(),
						pointType) != engine::g_pointExpressionNames.end() ||
					listedPlugins.count(pointType) != 0;
				if (!known)
					unlisted.insert(pointType);
			}
		for (const std::string& pointType : unlisted)
		{
			if (type == pointType)
				showType(expressionLabel(pointType), true);
			items += R"(<menuitem type="toggle" data-i18n-user="" expression-type=")" + pointType + R"(">)" +
				Rml::StringUtilities::EncodeRml(expressionLabel(pointType)) + "</menuitem>";
		}
		for (const Rml::ObserverPtr<Rml::Element>& menu : m_menus)
			if (Rml::Element* element = menu.get();
				element != nullptr && element->GetId().rfind("key-expression", 0) == 0)
			{
				if (items != m_expressionItems)
				{
					element->SetInnerRML(items);
					m_expressionItems = items;
				}
				for (int i = 0; i < element->GetNumChildren(); ++i)
					if (Rml::Element* item = element->GetChild(i);
						(attribute(*item, "expression-type") == type) != item->HasAttribute("checked"))
					{
						if (item->HasAttribute("checked"))
							item->RemoveAttribute("checked");
						else
							item->SetAttribute("checked", "");
					}
			}
		if (!m_expressionOpen)
			return;
		// Each selected note's points, as the gesture going on changes them, on the editor's span.
		const auto [from, to] = expressionSpan();
		std::string rml;
		// Joined by the note display's pixels, which are coarser than the editor's over notes narrower than its button.
		const int64_t pixel = ticksPerPixel();
		const bool previewing = m_gesture == Gesture::Expression || m_gesture == Gesture::ExpressionMove ||
			m_gesture == Gesture::ExpressionSmart;
		for (const Note* note : notes)
		{
			Json preview;
			const Json* points = &note->expressions;
			if (m_gesture == Gesture::Expression)
			{
				preview = edited(*note);
				points = &preview;
			}
			else if (m_gesture == Gesture::ExpressionMove || m_gesture == Gesture::ExpressionSmart)
			{
				preview = transformed(*note);
				points = &preview;
			}
			std::set<int64_t> selectedPositions;
			if (!previewing || m_gesture == Gesture::Expression)
				for (const ExpressionPointKey& key : m_expressionSelected)
					if (std::get<0>(key) == note->part && std::get<1>(key) == note->id)
						selectedPositions.insert(std::get<2>(key));
			rml += stepsRml(*points, type, note->start - from, to - from, note->length, pixel,
				expressionColor(note->part, type), selectedPositions.empty() ? nullptr : &selectedPositions);
		}
		rml += R"(<div class="tool-rectangle"/>)";
		// Compared with what was set last, as the notes are: the element's own RML never equals it, and rebuilding the
		// lines would free one that a mouse event still goes through.
		if (Rml::Element* area = editor->QuerySelector(".key-expression-area");
			area != nullptr && rml != m_expressionRml)
		{
			area->SetInnerRML(rml);
			m_expressionRml = rml;
		}
		placeExpression();
	}

	void KeyEditor::paint(const Rml::Event& event)
	{
		Rml::Element* area = m_root.get()->QuerySelector(".key-expression-area");
		if (area == nullptr)
			return;
		const Rml::Vector2f origin = area->GetAbsoluteOffset(Rml::BoxArea::Border);
		const Rml::Vector2f size = area->GetBox().GetSize(Rml::BoxArea::Border);
		const auto [from, to] = expressionSpan();
		const double x =
			std::clamp((event.GetParameter("mouse_x", 0.0F) - origin.x) / std::max(size.x, 1.0F), 0.0F, 1.0F);
		// At the right edge the last tick of the last note, where a point still plays.
		int64_t ticks = std::min<int64_t>(from + std::llround(x * static_cast<double>(to - from)), to - 1);
		// Horizontal Snap (p. 1309): horizontal edits stick to the editor's grid.
		if (horizontalSnap())
			ticks = std::clamp<int64_t>(snap(static_cast<double>(ticks), false), from, std::max<int64_t>(to - 1, from));
		// The erase tool takes the points within a few dp of the mouse too, so that a click deletes one.
		const Rml::Context* context = m_root.get()->GetContext();
		const float ratio = context != nullptr ? context->GetDensityIndependentPixelRatio() : 1.0F;
		const int64_t slack = m_tool == KeyTool::Erase
			? std::llround(g_edge * ratio / std::max(size.x, 1.0F) * static_cast<double>(to - from))
			: 0;
		m_paintFrom = std::min(m_paintFrom, ticks - slack);
		m_paintTo = std::max(m_paintTo, ticks + slack);
		if (m_tool == KeyTool::Draw)
		{
			const std::string type = m_view.value("expressionType", std::string("tuning"));
			const auto [low, high] = expressionRange(type);
			const double y = std::clamp(
				1.0F - ((event.GetParameter("mouse_y", 0.0F) - origin.y) / std::max(size.y, 1.0F)), 0.0F, 1.0F);
			double value = low + (y * (high - low));
			// Vertical Snap (p. 1309): with Shift, tuning goes in semitone steps.
			if (type == "tuning" && event.GetParameter("shift_key", 0) != 0)
				value = std::round(value);
			m_painted[ticks] = value;
			m_paintedValue = value;
		}
		renderExpression();
	}

	Json KeyEditor::edited(const Note& note) const
	{
		const std::string type = m_view.value("expressionType", std::string("tuning"));
		Json points = Json::array();
		const bool oneShot = oneShotActive() && m_tool == KeyTool::Draw;
		const Json oneShotPoints = oneShot ? drawn(note) : Json();
		if (oneShot && oneShotPoints.empty())
			return note.expressions;
		for (const Json& point : note.expressions)
		{
			const int64_t at = note.start + point.at("position").get<int64_t>();
			if (point.at("type") != type || (!oneShot && (at < m_paintFrom || at > m_paintTo)))
				points.push_back(point);
		}
		for (Json point : oneShot ? oneShotPoints : drawn(note))
		{
			point["type"] = type;
			points.push_back(std::move(point));
		}
		std::stable_sort(points.begin(), points.end(), [](const Json& a, const Json& b)
			{ return a.at("position").get<int64_t>() < b.at("position").get<int64_t>(); });
		return points;
	}

	Json KeyEditor::drawn(const Note& note) const
	{
		Json points = Json::array();
		// One-Shot Mode (p. 1309): a click with the draw tool sets one fixed value at the note's start.
		if (oneShotActive() && m_tool == KeyTool::Draw)
		{
			const bool reached = std::any_of(m_painted.begin(), m_painted.end(),
				[&](const auto& each) { return each.first >= note.start && each.first < note.start + note.length; });
			if (reached)
				points.push_back({{"position", 0}, {"value", m_paintedValue}});
			return points;
		}
		std::optional<double> previous;
		for (const auto& [ticks, value] : m_painted)
			if (ticks >= note.start && ticks < note.start + note.length && std::exchange(previous, value) != value)
				points.push_back({{"position", ticks - note.start}, {"value", value}});
		return points;
	}

	KeyEditor::ExpressionBox KeyEditor::expressionBox() const
	{
		ExpressionBox box;
		Rml::Element* root = m_root.get();
		Rml::Element* area = root != nullptr ? root->QuerySelector(".key-expression-area") : nullptr;
		if (area == nullptr)
			return box;
		const Rml::Vector2f origin = area->GetAbsoluteOffset(Rml::BoxArea::Border);
		const Rml::Vector2f size = area->GetBox().GetSize(Rml::BoxArea::Border);
		box.x = origin.x;
		box.y = origin.y;
		box.width = size.x;
		box.height = size.y;
		const Rml::Context* context = root->GetContext();
		box.ratio = context != nullptr ? context->GetDensityIndependentPixelRatio() : 1.0F;
		const auto [from, to] = expressionSpan();
		box.from = from;
		box.to = to;
		return box;
	}

	bool KeyEditor::expressionPointSelected(uint64_t part, uint64_t id, int64_t position) const
	{
		return m_expressionSelected.count({part, id, position}) != 0;
	}

	std::optional<KeyEditor::ExpressionPointKey> KeyEditor::expressionPointAt(float mouseX, float mouseY) const
	{
		const ExpressionBox box = expressionBox();
		if (box.width <= 0.0F || box.height <= 0.0F || box.to <= box.from)
			return std::nullopt;
		const std::string type = m_view.value("expressionType", std::string("tuning"));
		const auto [low, high] = expressionRange(type);
		const float radius = g_edge * box.ratio;
		std::optional<ExpressionPointKey> best;
		float bestDistance = radius * radius;
		for (const Note* note : expressionNotes())
			for (const Json& point : note->expressions)
			{
				if (point.at("type") != type)
					continue;
				const int64_t position = point.at("position").get<int64_t>();
				if (position < 0 || position >= note->length)
					continue;
				const float x = box.x +
					(static_cast<float>(static_cast<double>(note->start + position - box.from) /
						 static_cast<double>(box.to - box.from)) *
						box.width);
				const float value =
					std::clamp(static_cast<float>((point.at("value").get<double>() - low) / (high - low)), 0.0F, 1.0F);
				const float y = box.y + ((1.0F - value) * box.height);
				const float distance = ((mouseX - x) * (mouseX - x)) + ((mouseY - y) * (mouseY - y));
				if (distance <= bestDistance)
				{
					bestDistance = distance;
					best = ExpressionPointKey{note->part, note->id, position};
				}
			}
		return best;
	}

	KeyEditor::ExpressionSmart KeyEditor::expressionSmartAt(
		float mouseX, float mouseY, const ExpressionBox& box, bool alt)
	{
		if (box.width <= 0.0F || box.height <= 0.0F || box.ratio <= 0.0F)
			return ExpressionSmart::None;
		const float edge = g_expressionEdge * box.ratio;
		const float corner = g_expressionCorner * box.ratio;
		const float right = box.x + box.width;
		const float bottom = box.y + box.height;
		if (mouseX < box.x || mouseX > right || mouseY < box.y || mouseY > bottom)
			return ExpressionSmart::None;
		if (mouseY - box.y <= edge)
		{
			if (std::abs(mouseX - ((box.x + right) / 2.0F)) <= corner)
				return ExpressionSmart::ScaleVertically;
			if (mouseX - box.x <= corner)
				return alt ? ExpressionSmart::CompressLeft : ExpressionSmart::TiltLeft;
			if (right - mouseX <= corner)
				return alt ? ExpressionSmart::CompressRight : ExpressionSmart::TiltRight;
			return ExpressionSmart::MoveVertically;
		}
		if (bottom - mouseY <= edge)
			return ExpressionSmart::Stretch;
		if (right - mouseX <= edge && std::abs(mouseY - ((box.y + bottom) / 2.0F)) <= corner)
			return alt ? ExpressionSmart::ScaleAroundRelative : ExpressionSmart::ScaleAroundAbsolute;
		return ExpressionSmart::None;
	}

	bool KeyEditor::oneShotOnly() const
	{
		const std::string type = m_view.value("expressionType", std::string("tuning"));
		return std::any_of(m_pluginExpressions.begin(), m_pluginExpressions.end(),
			[&type](const PluginExpression& each) { return each.type == type && each.oneShot; });
	}

	bool KeyEditor::oneShotActive() const
	{
		return m_view.value("expressionOneShot", false) || oneShotOnly();
	}

	bool KeyEditor::hasExpressionClipboard() const
	{
		return m_expressionOpen && !m_expressionClipboard.empty() && !expressionNotes().empty();
	}

	std::vector<KeyEditor::ExpressionClipPoint> KeyEditor::selectedExpressionPoints(const Note& note) const
	{
		const std::string type = m_view.value("expressionType", std::string("tuning"));
		std::vector<ExpressionClipPoint> points;
		for (const Json& point : note.expressions)
			if (point.at("type") == type &&
				expressionPointSelected(note.part, note.id, point.at("position").get<int64_t>()))
				points.push_back({point.at("position").get<int64_t>(), point.at("value").get<double>()});
		return points;
	}

	void KeyEditor::copyExpressionSelection()
	{
		m_expressionClipboard.clear();
		for (const Note* note : expressionNotes())
			if (std::vector<ExpressionClipPoint> points = selectedExpressionPoints(*note); !points.empty())
				m_expressionClipboard.push_back(std::move(points));
	}

	void KeyEditor::deleteExpressionSelection()
	{
		if (!hasExpressionSelection())
			return;
		const std::string type = m_view.value("expressionType", std::string("tuning"));
		std::map<uint64_t, Json> changes;
		for (const Note* note : expressionNotes())
		{
			std::set<int64_t> positions;
			for (const ExpressionPointKey& key : m_expressionSelected)
				if (std::get<0>(key) == note->part && std::get<1>(key) == note->id)
					positions.insert(std::get<2>(key));
			for (const int64_t position : positions)
			{
				const bool exists =
					std::any_of(note->expressions.begin(), note->expressions.end(), [&](const Json& point)
						{ return point.at("type") == type && point.at("position").get<int64_t>() == position; });
				if (exists)
					changes[note->part].push_back(
						{{"id", note->id}, {"from", position}, {"to", position}, {"points", Json::array()}});
			}
		}
		m_expressionSelected.clear();
		renderExpression();
		Json commands = Json::array();
		for (auto& [part, items] : changes)
			commands.push_back({{"command", "note.replaceExpression"},
				{"parameters", {{"part", part}, {"type", type}, {"notes", items}}}});
		sendExpressionEdit(m_strings.text("undo.changeNoteExpression"), std::move(commands));
	}

	void KeyEditor::pasteExpressionSelection()
	{
		if (!hasExpressionClipboard())
			return;
		const std::vector<const Note*> notes = expressionNotes();
		const std::string type = m_view.value("expressionType", std::string("tuning"));
		const auto [low, high] = expressionRange(type);
		std::map<uint64_t, Json> changes;
		std::set<ExpressionPointKey> selection;
		for (size_t i = 0; i < notes.size(); ++i)
		{
			const Note* note = notes.at(i);
			const std::vector<ExpressionClipPoint>& source = m_expressionClipboard.at(i % m_expressionClipboard.size());
			Json points = Json::array();
			int64_t from = std::numeric_limits<int64_t>::max();
			int64_t to = std::numeric_limits<int64_t>::min();
			for (const ExpressionClipPoint& point : source)
			{
				const int64_t position = std::max<int64_t>(point.position, 0);
				points.push_back({{"position", position}, {"value", std::clamp(point.value, low, high)}});
				from = std::min(from, position);
				to = std::max(to, position);
				selection.emplace(note->part, note->id, position);
			}
			if (points.empty())
				continue;
			changes[note->part].push_back({{"id", note->id}, {"from", from}, {"to", to}, {"points", points}});
		}
		m_expressionSelected = std::move(selection);
		renderExpression();
		Json commands = Json::array();
		for (auto& [part, items] : changes)
			commands.push_back({{"command", "note.replaceExpression"},
				{"parameters", {{"part", part}, {"type", type}, {"notes", items}}}});
		sendExpressionEdit(m_strings.text("undo.changeNoteExpression"), std::move(commands));
	}

	std::pair<int64_t, double> KeyEditor::expressionMoveDelta() const
	{
		const ExpressionBox box = expressionBox();
		if (box.width <= 0.0F || box.height <= 0.0F)
			return {};
		const double dx = m_draggedTo ? m_draggedTo->first - m_pressedX : 0.0;
		const double dy = m_draggedTo ? m_draggedTo->second - m_pressedY : 0.0;
		const std::string type = m_view.value("expressionType", std::string("tuning"));
		const auto [low, high] = expressionRange(type);
		double dtTicks = (dx / std::max(static_cast<double>(box.width), 1.0)) * static_cast<double>(box.to - box.from);
		double valueDelta = -(dy / std::max(static_cast<double>(box.height), 1.0)) * (high - low);
		if (m_expressionConstrain)
		{
			if (std::abs(dx) >= std::abs(dy))
				valueDelta = 0.0;
			else
				dtTicks = 0.0;
		}
		int64_t dt = std::llround(dtTicks);
		if (horizontalSnap())
		{
			const int64_t target = snap(static_cast<double>(m_expressionAnchor) + dtTicks, false);
			dt = target - m_expressionAnchor;
		}
		return {dt, valueDelta};
	}

	Json KeyEditor::transformed(const Note& note) const
	{
		if (m_gesture != Gesture::ExpressionMove && m_gesture != Gesture::ExpressionSmart)
			return note.expressions;
		const ExpressionBox box = expressionBox();
		const double dx = m_draggedTo ? m_draggedTo->first - m_pressedX : 0.0;
		const double dy = m_draggedTo ? m_draggedTo->second - m_pressedY : 0.0;
		if (box.width <= 0.0F || box.height <= 0.0F || (dx == 0.0 && dy == 0.0))
			return note.expressions;
		const std::string type = m_view.value("expressionType", std::string("tuning"));
		const auto [low, high] = expressionRange(type);
		const double dxNorm = dx / std::max(static_cast<double>(box.width), 1.0);
		const double dyNorm = dy / std::max(static_cast<double>(box.height), 1.0);
		if (m_gesture == Gesture::ExpressionMove)
		{
			const auto [dt, valueDelta] = expressionMoveDelta();
			Json result = Json::array();
			for (const Json& point : note.expressions)
				if (!(point.at("type") == type &&
						expressionPointSelected(note.part, note.id, point.at("position").get<int64_t>())))
					result.push_back(point);
			const int64_t maximum = std::max<int64_t>(note.length - 1, 0);
			for (const ExpressionClipPoint& point : selectedExpressionPoints(note))
				result.push_back({{"type", type}, {"position", std::clamp<int64_t>(point.position + dt, 0, maximum)},
					{"value", std::clamp(point.value + valueDelta, std::min(low, high), std::max(low, high))}});
			std::stable_sort(result.begin(), result.end(), [](const Json& a, const Json& b)
				{ return a.at("position").get<int64_t>() < b.at("position").get<int64_t>(); });
			return result;
		}
		const int64_t length = std::max<int64_t>(note.length, 1);
		double first = 0.0;
		double last = 0.0;
		double minimum = high;
		double maximumValue = low;
		bool any = false;
		for (const Json& point : note.expressions)
		{
			if (point.at("type") != type)
				continue;
			const int64_t position = point.at("position").get<int64_t>();
			if (position < 0 || position >= length)
				continue;
			first = any ? std::min(first, static_cast<double>(position)) : static_cast<double>(position);
			last = any ? std::max(last, static_cast<double>(position)) : static_cast<double>(position);
			minimum = std::min(minimum, point.at("value").get<double>());
			maximumValue = std::max(maximumValue, point.at("value").get<double>());
			any = true;
		}
		const double delta = -dyNorm * (high - low);
		const double wide = std::clamp(1.0 + dxNorm, 0.05, 10.0);
		const double narrow = std::clamp(1.0 - dxNorm, 0.05, 10.0);
		const double dt = dxNorm * static_cast<double>(box.to - box.from);
		// Vertical scaling around a value, as the volume curve editor's: the highest point moves by delta, so the
		// curve's height changes by that much (p. 1310).
		const auto scaled = [&](double around, double value)
		{
			if (maximumValue > minimum)
				return around + ((value - around) * (maximumValue + delta - minimum) / (maximumValue - minimum));
			return value + delta;
		};
		Json result = Json::array();
		for (const Json& point : note.expressions)
		{
			const int64_t position = point.at("position").get<int64_t>();
			if (point.at("type") != type || position < 0 || position >= length)
			{
				result.push_back(point);
				continue;
			}
			const double originalValue = point.at("value").get<double>();
			double value = originalValue;
			auto newPosition = static_cast<double>(position);
			const double u = static_cast<double>(position) / static_cast<double>(length);
			switch (m_expressionSmart)
			{
			case ExpressionSmart::MoveVertically:
				value += delta;
				break;
			case ExpressionSmart::ScaleVertically:
				value = scaled(minimum, value); // from the curve's lowest point
				break;
			case ExpressionSmart::TiltLeft:
				if (u <= 0.5)
					value += delta * (1.0 - (u / 0.5));
				break;
			case ExpressionSmart::TiltRight:
				if (u >= 0.5)
					value += delta * ((u - 0.5) / 0.5);
				break;
			case ExpressionSmart::CompressLeft:
				if (u <= 0.5)
					newPosition = (0.5 + ((u - 0.5) * narrow)) * static_cast<double>(length);
				break;
			case ExpressionSmart::CompressRight:
				if (u >= 0.5)
					newPosition = (0.5 + ((u - 0.5) * wide)) * static_cast<double>(length);
				break;
			case ExpressionSmart::ScaleAroundRelative:
				value = scaled(any ? (minimum + maximumValue) / 2.0 : (low + high) / 2.0, value);
				break;
			case ExpressionSmart::ScaleAroundAbsolute:
				value = scaled((low + high) / 2.0, value);
				break;
			case ExpressionSmart::Stretch:
				// From the curve's left edge, as the volume curve editor stretches from its box's left.
				if (any && last > first)
					newPosition = first +
						((static_cast<double>(position) - first) * std::max(0.0, (last - first) + dt) / (last - first));
				break;
			case ExpressionSmart::None:
				break;
			}
			int64_t moved = std::clamp<int64_t>(std::llround(newPosition), 0, std::max<int64_t>(length - 1, 0));
			if (horizontalSnap() && moved != position)
			{
				const int64_t snapped = snap(static_cast<double>(note.start + moved), false);
				moved = std::clamp<int64_t>(snapped - note.start, 0, std::max<int64_t>(length - 1, 0));
			}
			const double clamped = std::clamp(value, std::min(low, high), std::max(low, high));
			if (moved == position && clamped == originalValue)
			{
				result.push_back(point);
				continue;
			}
			Json changed = point;
			changed["position"] = moved;
			changed["value"] = clamped;
			result.push_back(std::move(changed));
		}
		return result;
	}

	void KeyEditor::expressionDragRect(const Rml::Event& event)
	{
		Rml::Element* rectangle =
			m_root.get() != nullptr ? m_root.get()->QuerySelector(".key-expression-area .tool-rectangle") : nullptr;
		if (rectangle == nullptr)
			return;
		const ExpressionBox box = expressionBox();
		if (box.width <= 0.0F || box.height <= 0.0F || box.ratio <= 0.0F)
			return;
		const float x0 = std::clamp(m_pressedX, box.x, box.x + box.width);
		const float y0 = std::clamp(m_pressedY, box.y, box.y + box.height);
		const float x1 = std::clamp(event.GetParameter("mouse_x", 0.0F), box.x, box.x + box.width);
		const float y1 = std::clamp(event.GetParameter("mouse_y", 0.0F), box.y, box.y + box.height);
		rectangle->SetClass("shown", true);
		rectangle->SetProperty(
			Rml::PropertyId::Left, Rml::Property((std::min(x0, x1) - box.x) / box.ratio, Rml::Unit::DP));
		rectangle->SetProperty(
			Rml::PropertyId::Top, Rml::Property((std::min(y0, y1) - box.y) / box.ratio, Rml::Unit::DP));
		rectangle->SetProperty(Rml::PropertyId::Width, Rml::Property(std::abs(x1 - x0) / box.ratio, Rml::Unit::DP));
		rectangle->SetProperty(Rml::PropertyId::Height, Rml::Property(std::abs(y1 - y0) / box.ratio, Rml::Unit::DP));
	}

	void KeyEditor::expressionSelectRect(const Rml::Event& event)
	{
		if (Rml::Element* rectangle =
				m_root.get() != nullptr ? m_root.get()->QuerySelector(".key-expression-area .tool-rectangle") : nullptr)
			rectangle->SetClass("shown", false);
		if (!dragged(event))
			return;
		const ExpressionBox box = expressionBox();
		if (box.width <= 0.0F || box.height <= 0.0F || box.to <= box.from)
			return;
		const float x0 =
			std::clamp(std::min(m_pressedX, event.GetParameter("mouse_x", 0.0F)), box.x, box.x + box.width);
		const float x1 =
			std::clamp(std::max(m_pressedX, event.GetParameter("mouse_x", 0.0F)), box.x, box.x + box.width);
		const float y0 =
			std::clamp(std::min(m_pressedY, event.GetParameter("mouse_y", 0.0F)), box.y, box.y + box.height);
		const float y1 =
			std::clamp(std::max(m_pressedY, event.GetParameter("mouse_y", 0.0F)), box.y, box.y + box.height);
		const std::string type = m_view.value("expressionType", std::string("tuning"));
		const auto [low, high] = expressionRange(type);
		const bool keep = m_pressShift || m_pressCtrl;
		std::set<ExpressionPointKey> selection = keep ? m_expressionSelected : std::set<ExpressionPointKey>{};
		for (const Note* note : expressionNotes())
			for (const Json& point : note->expressions)
			{
				if (point.at("type") != type)
					continue;
				const int64_t position = point.at("position").get<int64_t>();
				if (position < 0 || position >= note->length)
					continue;
				const double value = std::clamp((point.at("value").get<double>() - low) / (high - low), 0.0, 1.0);
				const float x = box.x +
					(static_cast<float>(static_cast<double>(note->start + position - box.from) /
						 static_cast<double>(box.to - box.from)) *
						box.width);
				const float y = box.y + (static_cast<float>(1.0 - value) * box.height);
				if (x < x0 || x > x1 || y < y0 || y > y1)
					continue;
				const ExpressionPointKey key{note->part, note->id, position};
				const auto found = selection.find(key);
				if (found == selection.end())
					selection.insert(key);
				else if (m_pressCtrl)
					selection.erase(found);
			}
		m_expressionSelected = std::move(selection);
		renderExpression();
	}

	void KeyEditor::expressionMoveDrag(const Rml::Event& event)
	{
		m_expressionConstrain = event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0;
		m_draggedTo = std::make_pair(event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F));
		renderExpression();
	}

	void KeyEditor::expressionSmartDrag(const Rml::Event& event)
	{
		m_expressionConstrain = event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0;
		m_draggedTo = std::make_pair(event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F));
		renderExpression();
	}

	void KeyEditor::endExpressionSelection(const Rml::Event& event)
	{
		const Gesture gesture = std::exchange(m_gesture, Gesture::None);
		const std::string type = m_view.value("expressionType", std::string("tuning"));
		if (gesture == Gesture::ExpressionMove)
		{
			m_expressionConstrain = event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0;
			m_draggedTo = std::make_pair(event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F));
			const auto [dt, valueDelta] = expressionMoveDelta();
			if (dt == 0 && valueDelta == 0.0)
			{
				renderExpression();
				return;
			}
			const auto [low, high] = expressionRange(type);
			std::map<uint64_t, Json> changes;
			std::set<ExpressionPointKey> selection;
			for (const Note* note : expressionNotes())
			{
				const std::vector<ExpressionClipPoint> selected = selectedExpressionPoints(*note);
				if (selected.empty())
					continue;
				std::set<int64_t> original;
				std::map<int64_t, Json> added;
				const int64_t maximum = std::max<int64_t>(note->length - 1, 0);
				for (const ExpressionClipPoint& point : selected)
				{
					original.insert(point.position);
					const int64_t position = std::clamp<int64_t>(point.position + dt, 0, maximum);
					const double value = std::clamp(point.value + valueDelta, std::min(low, high), std::max(low, high));
					added[position].push_back({{"position", position}, {"value", value}});
					selection.emplace(note->part, note->id, position);
				}
				for (const int64_t position : original)
					changes[note->part].push_back(
						{{"id", note->id}, {"from", position}, {"to", position}, {"points", Json::array()}});
				for (auto& [position, points] : added)
				{
					for (const Json& point : note->expressions)
						if (point.at("type") == type && point.at("position").get<int64_t>() == position &&
							!expressionPointSelected(note->part, note->id, position))
							points.push_back({{"position", position}, {"value", point.at("value")}});
					changes[note->part].push_back(
						{{"id", note->id}, {"from", position}, {"to", position}, {"points", points}});
				}
			}
			m_expressionSelected = std::move(selection);
			m_draggedTo.reset();
			renderExpression();
			Json commands = Json::array();
			for (auto& [part, items] : changes)
				commands.push_back({{"command", "note.replaceExpression"},
					{"parameters", {{"part", part}, {"type", type}, {"notes", items}}}});
			sendExpressionEdit(m_strings.text("undo.changeNoteExpression"), std::move(commands));
			return;
		}
		if (gesture == Gesture::ExpressionSmart)
		{
			m_gesture = Gesture::ExpressionSmart;
			m_expressionConstrain = event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0;
			m_draggedTo = std::make_pair(event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F));
			std::map<uint64_t, Json> changes;
			for (const Note* note : expressionNotes())
			{
				Json next = transformed(*note);
				if (next == note->expressions)
					continue;
				int64_t to = 0;
				for (const Json& point : note->expressions)
					if (point.at("type") == type)
						to = std::max(to, point.at("position").get<int64_t>());
				Json points = Json::array();
				for (const Json& point : next)
					if (point.at("type") == type)
					{
						points.push_back({{"position", point.at("position")}, {"value", point.at("value")}});
						to = std::max(to, point.at("position").get<int64_t>());
					}
				changes[note->part].push_back({{"id", note->id}, {"from", 0}, {"to", to}, {"points", points}});
			}
			m_expressionSelected.clear();
			m_expressionSmart = ExpressionSmart::None;
			m_draggedTo.reset();
			m_gesture = Gesture::None;
			renderExpression();
			Json commands = Json::array();
			for (auto& [part, items] : changes)
				commands.push_back({{"command", "note.replaceExpression"},
					{"parameters", {{"part", part}, {"type", type}, {"notes", items}}}});
			sendExpressionEdit(m_strings.text("undo.changeNoteExpression"), std::move(commands));
		}
	}

	// The info line (p. 1199): the first selected note's start, end and length in the ruler's time format, pitch,
	// velocities 0-127 and channel 1-16; .multiple with several notes selected. With a controller event of a lane
	// selected last, it shows that event's Type, Start, Value, Channel and Curve Type instead (p. 1181).
	void KeyEditor::renderInfo()
	{
		Rml::Element* line = m_root.get()->QuerySelector(".key-editor-info");
		if (line == nullptr)
			return;
		// What was selected last: the notes, or a controller event of a lane.
		const Json& noteSelection = m_view.value("selection", Json::array());
		const Json& controllerSelection = m_view.value("controllerSelection", Json::array());
		if (m_infoSeen)
		{
			if (controllerSelection != m_infoLastControllers && noteSelection == m_infoLastNotes)
				m_infoControllers = true;
			else if (noteSelection != m_infoLastNotes)
				m_infoControllers = false;
		}
		else
		{
			m_infoControllers = !controllerSelection.empty() && noteSelection.empty();
			m_infoSeen = true;
		}
		m_infoLastNotes = noteSelection;
		m_infoLastControllers = controllerSelection;
		const bool controllers = m_infoControllers && !controllerSelection.empty();
		const std::vector<const Note*> notes = selectedNotes();
		setClass(line, "empty", !controllers && notes.empty());
		setClass(line, "multiple", controllers ? controllerSelection.size() > 1 : notes.size() > 1);
		setClass(line, "controllers", controllers);
		// The fields of the kind not shown are unavailable.
		Rml::ElementList fields;
		line->QuerySelectorAll(fields, ".info-field");
		for (Rml::Element* field : fields)
		{
			const std::string name = attribute(*field, "info-field");
			const bool isController = name == "controllerType" || name == "controllerStart" ||
				name == "controllerValue" || name == "controllerChannel" || name == "curveType";
			setClass(field, "unavailable", isController != controllers);
		}
		if (controllers)
		{
			// The first selected controller event, as the project has it.
			const Json& chosen = controllerSelection.at(0);
			const uint64_t partId = chosen.at("part").get<uint64_t>();
			int64_t partStart = 0;
			for (const Part& part : m_parts)
				if (part.id == partId)
					partStart = part.start;
			const Json* event = nullptr;
			if (m_project.contains("midiParts"))
				for (const Json& part : m_project.at("midiParts"))
					if (part.at("id") == partId)
						for (const Json& each : part.at("controllers"))
							if (each.at("id") == chosen.at("controller"))
								event = &each;
			if (event == nullptr)
				return;
			const std::string type = event->at("type").get<std::string>();
			const int number = event->value("number", 0);
			const double value = event->value("value", 0.0);
			const bool curves = controllerTypeCanCurve(type);
			setClass(line->QuerySelector(".info-field[info-field=curveType]"), "unavailable", !curves);
			const TimeContext time = projectTime(m_project, m_userFramesPerSecond);
			const TimeFormat format = editorTimeFormat(m_view, m_project); // the ruler's format (pp. 1132, 1199)
			const double start = time.tempo.toSeconds(partStart + event->at("position").get<int64_t>());
			// The value as the event's kind shows it, with the list editor's conversions (ui/controllerlanes.h): a
			// program change's program number, a pitch bend in -8192 to 8191, a registered or assignable
			// controller's 14 bits, controllers and pressure in MIDI 1.0's 0-127; a dynamics event's symbol. SysEx,
			// dynamics and directions have no channel, and but for the symbols no value.
			std::string controllerValue;
			if (type == "dynamics")
				controllerValue = event->value("dynamics", "");
			else if (!event->contains("channel"))
				controllerValue = "";
			else if (type == "program")
				controllerValue = std::to_string(number);
			else if (type == "pitchBend")
				controllerValue = std::to_string(pitchBendValueMidi1(value));
			else if (type == "registered" || type == "assignable")
				controllerValue = std::to_string(parameterValueMidi1(value));
			else
				controllerValue = std::to_string(controllerValueMidi1(value));
			const std::map<std::string, std::string> texts = {{"controllerType", m_lanes->displayName(type, number)},
				{"controllerStart", formatTime(format, start, time)}, {"controllerValue", std::move(controllerValue)},
				{"controllerChannel",
					event->contains("channel") ? std::to_string(event->at("channel").get<int>() + 1) : std::string()}};
			for (const auto& [field, text] : texts)
				if (Rml::Element* display = line->QuerySelector("textdisplay[field=" + field + "]");
					display != nullptr && attribute(*display, "value") != text)
					display->SetAttribute("value", text);
			if (curves)
				if (Rml::Element* select = line->QuerySelector("select[field=curveType]"))
				{
					// Filling the list sends a change, which is the display's, not the user's.
					const widgets::Options options = {
						{"step", m_strings.text("keyEditor.step")}, {"ramp", m_strings.text("keyEditor.ramp")}};
					const bool showing = m_infoShowing;
					m_infoShowing = true;
					widgets::fill(
						*select, options, event->value("curve", std::string("step")) == "ramp" ? "ramp" : "step");
					m_infoShowing = showing;
				}
			return;
		}
		if (notes.empty())
			return;
		const Note& first = *notes.front();
		const TimeContext time = projectTime(m_project, m_userFramesPerSecond);
		const TimeFormat format = editorTimeFormat(m_view, m_project); // the ruler's format (pp. 1132, 1199)
		const double start = time.tempo.toSeconds(first.start);
		const double end = time.tempo.toSeconds(first.start + first.length);
		const std::map<std::string, std::string> texts = {{"start", formatTime(format, start, time)},
			{"end", formatTime(format, end, time)}, {"length", formatLength(format, start, end, time)},
			{"pitch", engine::midi::pitchName(first.pitch)},
			{"velocity", std::to_string(std::lround(first.velocity * g_maxVelocity))},
			{"releaseVelocity", std::to_string(std::lround(first.releaseVelocity * g_maxVelocity))},
			{"channel", std::to_string(first.channel + 1)}, {"articulations", joinNames(first.articulations)},
			{"lyric", first.lyric}};
		if (Rml::Element* select = line->QuerySelector("select[field=voice]"))
		{
			// Filling the list sends a change, which is the display's, not the user's.
			const bool showing = std::exchange(m_infoShowing, true);
			widgets::fill(*select,
				{{"-1", m_strings.text("keyEditor.noVoice")}, {"0", m_strings.text("eventColors.voiceSoprano")},
					{"1", m_strings.text("eventColors.voiceAlto")}, {"2", m_strings.text("eventColors.voiceTenor")},
					{"3", m_strings.text("eventColors.voiceBass")}},
				std::to_string(first.voice));
			m_infoShowing = showing;
		}
		const Json* map = articulationMap(first);
		setClass(line->QuerySelector(".info-field[info-field=articulations]"), "unknown",
			unknownArticulations(map, first.articulations, "attribute"));
		const std::string items = articulationItems(map, "attribute", first.articulations);
		if (Rml::Element* menu = m_menus.back().get(); menu != nullptr && items != m_articulationMenuRml)
		{
			menu->SetInnerRML(items);
			localize(*menu, m_strings);
			m_articulationMenuRml = items;
		}
		for (const auto& [field, text] : texts)
			if (Rml::Element* display = line->QuerySelector("textdisplay[field=" + field + "]");
				display != nullptr && attribute(*display, "value") != text)
				display->SetAttribute("value", text);
	}

	const KeyEditor::Note* KeyEditor::note(uint64_t part, uint64_t id) const
	{
		for (const Note& each : m_notes)
			if (each.part == part && each.id == id)
				return &each;
		return nullptr;
	}

	const KeyEditor::Note* KeyEditor::noteOf(Rml::Element* element) const
	{
		const Rml::Element* found = withAttribute(element, "note", m_root.get());
		return found == nullptr ? nullptr : note(idAttribute(*found, "part"), idAttribute(*found, "note"));
	}

	bool KeyEditor::selected(const Note& note) const
	{
		return std::find(m_selection.begin(), m_selection.end(), std::make_pair(note.part, note.id)) !=
			m_selection.end();
	}

	// By start, then pitch.
	std::vector<const KeyEditor::Note*> KeyEditor::selectedNotes() const
	{
		std::vector<const Note*> notes;
		for (const Note& each : m_notes)
			if (selected(each) && listed(each.pitch)) // the notes of sounds the list hides aren't edited
				notes.push_back(&each);
		std::stable_sort(notes.begin(), notes.end(),
			[](const Note* a, const Note* b) { return std::tie(a->start, a->pitch) < std::tie(b->start, b->pitch); });
		return notes;
	}

	std::vector<const KeyEditor::Note*> KeyEditor::expressionNotes() const
	{
		if (m_expressionTarget.empty())
			return selectedNotes();
		std::vector<const Note*> notes;
		for (const auto& [part, id] : m_expressionTarget)
			if (const Note* found = note(part, id); found != nullptr && found->editable)
				notes.push_back(found);
		std::stable_sort(notes.begin(), notes.end(),
			[](const Note* a, const Note* b) { return std::tie(a->start, a->pitch) < std::tie(b->start, b->pitch); });
		return notes;
	}

	const KeyEditor::Part* KeyEditor::partAt(int64_t ticks) const
	{
		const Part* found = nullptr;
		for (const Part& part : m_parts)
			if (part.editable && ticks >= part.start && ticks < part.end &&
				(found == nullptr || Json(part.id) == m_view.at("activePart")))
				found = &part;
		return found;
	}

	std::pair<double, int> KeyEditor::at(const Rml::Event& event) const
	{
		return at(event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F));
	}

	std::pair<double, int> KeyEditor::at(float mouseX, float mouseY) const
	{
		Rml::Element* grid = m_root.get()->QuerySelector(".key-editor-grid");
		if (grid == nullptr)
			return {0.0, 0};
		const Rml::Vector2f origin = grid->GetAbsoluteOffset(Rml::BoxArea::Border);
		const Rml::Vector2f size = grid->GetBox().GetSize(Rml::BoxArea::Border);
		const float x = (mouseX - origin.x) / std::max(size.x, 1.0F);
		const float y = (mouseY - origin.y) / std::max(size.y, 1.0F);
		const int rows = static_cast<int>(m_order.size());
		const int row = std::clamp(static_cast<int>(std::floor(y * static_cast<float>(rows))), 0, rows - 1);
		return {axisTicks(static_cast<double>(x), m_from, m_to, m_tempo), m_order.at(static_cast<size_t>(row))};
	}

	// The quantize grid (quantize.set, p. 1196), which counts from each bar's start (ui/editorgrid.h); Ctrl (Cmd)
	// switches Snap over (p. 1213).
	int64_t KeyEditor::grid(int pitch) const
	{
		// The drum editor's Use Snap from Drum Map (p. 1227): the sound's snap.
		if (const Json* map = m_drum && pitch >= 0 && m_view.value("gridType", "") == "drumMap" ? activeMap() : nullptr)
			return soundSnap(*map, pitch);
		// Adapt to Zoom (#1493, p. 1227): the finest note value, from a half note down to a 64th, at least
		// g_minGridWidth wide.
		if (m_drum && m_view.value("gridType", "") == "zoom")
		{
			const double width = gridWidth();
			const auto range = static_cast<double>(m_to - m_from);
			int64_t step = 2 * time::g_ticksPerQuarter;
			for (int64_t each = step; each >= time::g_ticksPerQuarter / 16; each /= 2)
				if (static_cast<double>(each) / range * width >= g_minGridWidth)
					step = each;
			return step;
		}
		return quantizeGrid();
	}

	int64_t KeyEditor::quantizeGrid() const
	{
		const std::string grid = m_project.value("quantize", Json::object()).value("grid", std::string("1/16"));
		return engine::midi::noteValueFromString(grid).value_or(engine::midi::NoteValue{}).ticks();
	}

	int64_t KeyEditor::soundSnap(const Json& map, int pitch)
	{
		const std::string snap = map.at("sounds").at(static_cast<size_t>(pitch)).at("snap").get<std::string>();
		return engine::midi::noteValueFromString(snap).value_or(engine::midi::NoteValue{}).ticks();
	}

	int64_t KeyEditor::snap(double ticks, bool off, int pitch) const
	{
		if (off)
			return std::llround(ticks);
		return nearestGridLine(m_time.signatures, ticks, grid(pitch));
	}

	int64_t KeyEditor::lengthQuantize(int pitch) const
	{
		const std::string length = m_view.value("lengthQuantize", std::string("link"));
		if (length == "drumMap")
		{
			const Json* map = activeMap();
			return map != nullptr ? soundSnap(*map, pitch) : quantizeGrid();
		}
		// Linked to the quantize grid, as editor.set's link and step input's noteLength, also with Adapt to Zoom.
		if (length == "link")
			return quantizeGrid();
		return engine::midi::noteValueFromString(length).value_or(engine::midi::NoteValue{}).ticks();
	}

	void KeyEditor::select(std::vector<std::pair<uint64_t, uint64_t>> notes)
	{
		m_selection = std::move(notes);
		render(); // at once; editor.changed confirms it
		++m_selectionsOut;
		showLanes();
		m_binding.send("editor.set", {{"editor", m_name}, {"selection", selectionJson()}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!result.ok())
					logging::warning("The key editor cannot select notes: {}", result.error);
				if (alive.expired() || --m_selectionsOut != 0)
					return;
				// The engine's editor.changed comes before the answer: once all are answered, the view has the
				// selection the editor shows, unless the last one was refused, as when another client had just deleted
				// the note. Then the view's selection shows again (#1897).
				if (std::vector<std::pair<uint64_t, uint64_t>> shown = viewSelection(); shown != m_selection)
				{
					m_selection = std::move(shown);
					render();
					showLanes();
				}
			});
	}

	void KeyEditor::selectWhere(const EventFilter& filter)
	{
		std::vector<std::pair<uint64_t, uint64_t>> notes;
		for (const Note& each : m_notes)
			if (each.editable && listed(each.pitch) && filter(each.start, each.start + each.length, selected(each)))
				notes.emplace_back(each.part, each.id);
		select(std::move(notes));
	}

	void KeyEditor::selectNeighbour(bool next, bool extend)
	{
		std::vector<const Note*> notes;
		for (const Note& each : m_notes)
			if (each.editable && listed(each.pitch))
				notes.push_back(&each);
		std::sort(notes.begin(), notes.end(), [](const Note* a, const Note* b)
			{ return std::tie(a->start, a->pitch, a->id) < std::tie(b->start, b->pitch, b->id); });
		std::vector<bool> chosen;
		chosen.reserve(notes.size());
		for (const Note* each : notes)
			chosen.push_back(selected(*each));
		const std::optional<size_t> found = neighbourOf(chosen, next);
		if (!found)
			return;
		const Note note = *notes.at(*found);
		std::vector<std::pair<uint64_t, uint64_t>> selection;
		if (extend)
			selection = m_selection;
		selection.emplace_back(note.part, note.id);
		select(std::move(selection));
		if (zoomsTime() && (note.start < m_from || note.start >= m_to))
			showRange(static_cast<double>(note.start), next ? 0.75 : 0.25, static_cast<double>(m_to - m_from));
		// Its row, where the note display doesn't show it.
		Rml::Element* root = m_root.get();
		Rml::Element* grid = root != nullptr ? root->QuerySelector(".key-editor-grid") : nullptr;
		if (grid != nullptr && !m_order.empty())
		{
			const auto [top, bottom] = shownArea();
			const float height = grid->GetBox().GetSize(Rml::BoxArea::Border).y / static_cast<float>(m_order.size());
			const float y = grid->GetAbsoluteOffset(Rml::BoxArea::Border).y +
				(height * static_cast<float>(m_rowOf.at(static_cast<size_t>(shownPitch(note)))));
			if (y < top.y || y + height > bottom.y)
				scrollToPitch(shownPitch(note));
		}
		if (m_view.value("acousticFeedback", false))
			sound(shownPitch(note));
	}

	std::vector<MidiEvent> KeyEditor::selectedEvents() const
	{
		std::vector<MidiEvent> events;
		for (const Note* each : selectedNotes())
			events.push_back({each->part, each->id, true});
		for (const Json& each : m_view.value("controllerSelection", Json::array()))
			events.push_back({each.at("part").get<uint64_t>(), each.at("controller").get<uint64_t>(), false});
		return events;
	}

	int64_t KeyEditor::partStart(uint64_t part) const
	{
		for (const Part& each : m_parts)
			if (each.id == part)
				return each.start;
		return 0;
	}

	void KeyEditor::repeatSelected(int64_t count)
	{
		const std::vector<const Note*> notes = selectedNotes();
		if (notes.empty())
			return;
		int64_t end = 0;
		for (const Note* each : notes)
			end = std::max(end, each->start + each->length);
		sendCopies(m_binding, m_name, m_strings.text("undo.duplicate"),
			repeatsOf(m_project, selectedEvents(), end - notes.front()->start, count));
	}

	void KeyEditor::nudge(bool left)
	{
		const std::vector<const Note*> notes = selectedNotes();
		if (notes.empty())
			return;
		int64_t step = nudgeTicks(m_project, projectTime(m_project, m_userFramesPerSecond), m_snapSettings,
			m_nudgeSettings, notes.front()->start);
		if (left)
			for (const Note* each : notes)
				step = std::min(step, each->start - partStart(each->part));
		if (step <= 0)
			return;
		// As note.move within each part, from where the engine has the notes, as transposing does (#2109).
		std::map<uint64_t, std::pair<Json, Json>> byPart;
		for (const MidiEvent& each : selectedEvents())
		{
			auto& [ids, controllers] = byPart.try_emplace(each.part, Json::array(), Json::array()).first->second;
			(each.note ? ids : controllers).push_back(each.id);
		}
		Json commands = Json::array();
		for (auto& [part, ids] : byPart)
			commands.push_back({{"command", "note.move"},
				{"parameters",
					{{"part", part}, {"notes", std::move(ids.first)}, {"controllers", std::move(ids.second)},
						{"target", part}, {"ticks", left ? -step : step}}}});
		m_binding.send("history.transaction",
			{{"description", m_strings.text("undo.changeNotes")}, {"commands", std::move(commands)}});
	}

	void KeyEditor::copyDragged(int64_t dt, int rows)
	{
		for (const Note* each : selectedNotes())
			if (each->start + dt < partStart(each->part) || shifted(each->pitch, rows) < 0)
				return; // nothing goes before its part or out of the pitches, as in a move
		sendCopies(m_binding, m_name, m_strings.text("undo.addNotes"),
			copiesOf(m_project, selectedEvents(),
				[this, dt, rows](uint64_t& /*part*/, Json& event)
				{
					event["position"] = std::max<int64_t>(event.at("position").get<int64_t>() + dt, 0);
					if (const auto pitch = event.find("pitch"); pitch != event.end())
						*pitch = shifted(pitch->get<int>(), rows);
				}));
	}

	void KeyEditor::setView(Json parameters)
	{
		parameters["editor"] = m_name;
		m_binding.send("editor.set", std::move(parameters));
	}

	void KeyEditor::edit(const std::string& description, Json commands, std::function<void(const engine::Result&)> done)
	{
		if (commands.empty())
			return;
		if (commands.size() == 1)
			m_binding.send(commands[0].at("command").get<std::string>(), commands[0].at("parameters"), std::move(done));
		else
			m_binding.send("history.transaction", {{"description", description}, {"commands", std::move(commands)}},
				std::move(done));
	}

	bool KeyEditor::expressionBehind() const
	{
		return m_expressionAnswered < m_expressionEdits || m_read < m_expressionChanged;
	}

	void KeyEditor::addNotes(const Part& part, const std::vector<std::pair<int64_t, int>>& starts, int64_t length,
		std::optional<double> velocity)
	{
		const double inserted = velocity.value_or(m_view.value("insertVelocity", 100.0 / g_maxVelocity));
		Json notes = Json::array();
		for (const auto& [start, pitch] : starts)
			notes.push_back({{"position", start - part.start}, {"length", std::max<int64_t>(length, 1)},
				// Shown at the pitch it plays with Indicate Transpositions, under the mouse.
				{"pitch", std::clamp(pitch - transposition(part.id, start), 0, g_pitches - 1)},
				{"velocity", inserted}});
		m_binding.send("note.add", {{"part", part.id}, {"notes", notes}});
	}

	int KeyEditor::transposition(uint64_t part, int64_t ticks) const
	{
		const auto found = m_view.find("transpositions");
		if (m_drum || found == m_view.end())
			return 0;
		for (const Json& each : *found)
		{
			if (each.at("part") != part)
				continue;
			const Json& steps = each.at("steps");
			int semitones = steps.empty() ? 0 : steps.front().at("semitones").get<int>();
			for (const Json& step : steps)
				if (step.at("position").get<int64_t>() <= ticks)
					semitones = step.at("semitones").get<int>();
			return semitones;
		}
		return 0;
	}

	int KeyEditor::shownPitch(const Note& note) const
	{
		return std::clamp(note.pitch + transposition(note.part, note.start), 0, g_pitches - 1);
	}

	int KeyEditor::shifted(int pitch, int rows) const
	{
		const int row = m_rowOf.at(static_cast<size_t>(pitch)) + rows;
		return row >= 0 && row < static_cast<int>(m_order.size()) ? m_order.at(static_cast<size_t>(row)) : -1;
	}

	bool KeyEditor::step(int steps)
	{
		if (!m_view.value("stepInput", false))
			return false;
		m_binding.send("editor.step", {{"editor", m_name}, {"steps", steps}});
		return true;
	}

	bool KeyEditor::canRemove(const Rml::Element* zone) const
	{
		return onLane(zone) ? m_lanes->canRemove() : (hasExpressionSelection() || hasSelection());
	}

	void KeyEditor::removeSelected(const Rml::Element* zone)
	{
		if (onLane(zone))
			m_lanes->removeSelected();
		else if (hasExpressionSelection())
			deleteExpressionSelection();
		else
			removeNotes(selectedNotes());
	}

	void KeyEditor::removeNotes(const std::vector<const Note*>& notes)
	{
		std::map<uint64_t, Json> byPart;
		for (const Note* note : notes)
			byPart[note->part].push_back(note->id);
		Json commands = Json::array();
		for (auto& [part, ids] : byPart)
			commands.push_back({{"command", "note.remove"}, {"parameters", {{"part", part}, {"notes", ids}}}});
		edit(m_strings.text("undo.removeNotes"), std::move(commands));
	}

	bool KeyEditor::hasZone(const Rml::Element* zone) const
	{
		return zone != nullptr && (zone == m_root.get() || (m_lanes && zone == m_lanes->zone()));
	}

	bool KeyEditor::onLane(const Rml::Element* zone) const
	{
		return m_lanes && zone != nullptr && zone == m_lanes->zone() && m_lanes->laneFocused();
	}

	bool KeyEditor::onControllerLane(const Rml::Element* zone) const
	{
		return onLane(zone) && m_lanes->controllerLaneFocused();
	}

	bool KeyEditor::canCopy(const Rml::Element* zone) const
	{
		return onControllerLane(zone) ? m_lanes->hasSelection() : (hasExpressionSelection() || hasSelection());
	}

	bool KeyEditor::canPaste(const Rml::Element* zone) const
	{
		if (onControllerLane(zone))
			return m_clipboardNotes + m_clipboardControllers > 0 && m_lanes->canPaste();
		return hasExpressionClipboard() || canPasteNotes();
	}

	// Copy (Mod+C, pp. 1180, 1189): the selected notes of every part go on the lane clipboard in one note.copy, so that
	// Paste on a lane makes modulation of all of them; on a controller lane its selected events.
	void KeyEditor::copySelected(const Rml::Element* zone)
	{
		if (onControllerLane(zone))
		{
			m_expressionClipboard.clear();
			m_lanes->copySelected();
			return;
		}
		if (hasExpressionSelection())
		{
			copyExpressionSelection();
			return;
		}
		const std::vector<const Note*> notes = selectedNotes();
		if (notes.empty())
			return;
		m_expressionClipboard.clear();
		m_binding.send("note.copy", {{"copies", copyList(notes)}});
	}

	// Cut (Mod+X, pp. 1133, 1160, 1189): one note.cut undo step "Cut" for the selected notes of every part, or on a
	// controller lane one controller.cut.
	void KeyEditor::cutSelected(const Rml::Element* zone)
	{
		if (onControllerLane(zone))
		{
			m_expressionClipboard.clear();
			m_lanes->cutSelected();
		}
		else if (hasExpressionSelection())
		{
			copyExpressionSelection();
			deleteExpressionSelection();
		}
		else
		{
			cutNotes(selectedNotes());
		}
	}

	void KeyEditor::cutNotes(const std::vector<const Note*>& notes)
	{
		if (notes.empty())
			return;
		m_expressionClipboard.clear();
		edit(m_strings.text("undo.cut"),
			Json::array({{{"command", "note.cut"}, {"parameters", {{"copies", copyList(notes)}}}}}));
	}

	void KeyEditor::paste(const Rml::Element* zone)
	{
		if (!canPaste(zone))
			return;
		if (onControllerLane(zone))
			m_lanes->paste();
		else if (hasExpressionClipboard())
			pasteExpressionSelection();
		else
			pasteNotes();
	}

	// Paste in the note display (pp. 1133, 1189): the notes on the lane clipboard land at the project cursor, in the
	// editable part there, one undo step "Paste".
	void KeyEditor::pasteNotes()
	{
		if (m_clipboardNotes <= 0)
			return;
		const int64_t at = m_lanes->cursorTicks();
		const Part* part = partAt(at);
		if (part == nullptr)
			return;
		edit(m_strings.text("undo.paste"),
			Json::array(
				{{{"command", "note.paste"}, {"parameters", {{"part", part->id}, {"position", at - part->start}}}}}));
	}

	Json KeyEditor::copyList(const std::vector<const Note*>& notes)
	{
		std::map<uint64_t, Json> byPart;
		for (const Note* note : notes)
			byPart[note->part].push_back(note->id);
		Json copies = Json::array();
		for (auto& [part, ids] : byPart)
			copies.push_back({{"part", part}, {"notes", std::move(ids)}});
		return copies;
	}

	bool KeyEditor::stepDynamics(const Rml::Element* zone, int steps)
	{
		return onLane(zone) && m_lanes->stepDynamics(steps);
	}

	// Relative to the pitches the engine has (note.move within each part), not to those shown: the OS's key repeats of
	// Up and Down come faster than the project read that shows the last step, and each must transpose once more
	// (#2109). The engine refuses a move past the pitches 0 to 127 for all of them, too.
	void KeyEditor::transpose(int semitones)
	{
		transposeNotes(selectedNotes(), semitones);
	}

	void KeyEditor::transposeNotes(const std::vector<const Note*>& notes, int semitones)
	{
		std::map<uint64_t, Json> byPart;
		for (const Note* note : notes)
		{
			const int pitch = note->pitch + semitones;
			if (pitch < 0 || pitch >= g_pitches)
				return; // the palette moves all or none
			byPart[note->part].push_back(note->id);
		}
		if (byPart.empty())
			return;
		Json commands = Json::array();
		for (auto& [part, ids] : byPart)
			commands.push_back({{"command", "note.move"},
				{"parameters", {{"part", part}, {"notes", ids}, {"target", part}, {"semitones", semitones}}}});
		// A transaction also for one part, so that the undo step is "Change notes", as for the other note edits.
		m_binding.send("history.transaction",
			{{"description", m_strings.text("undo.changeNotes")}, {"commands", std::move(commands)}});
	}

	// The note display's context menu (reference manual pp. 1189-1204). A right click in the note display records
	// what it was on: the note clicked when it isn't selected, else the selection; a note that isn't editable leaves
	// nothing for the menu to edit. The selection never changes.
	void KeyEditor::rightPress(Rml::Event& event)
	{
		const Rml::Element* root = m_root.get();
		Rml::Element* target = event.GetTargetElement();
		if (root == nullptr || target == nullptr || withClass(target, "key-editor-grid", root) == nullptr)
			return;
		m_noteMenuAt = at(event);
		m_noteMenuTarget.clear();
		m_noteMenuNote.reset();
		const Note* pressed = noteOf(target);
		if (pressed == nullptr)
			// The drum editor's diamonds are rotated, and a scrolled one may not hit-test as its note: the note
			// under the mouse in time and row is the one clicked.
			for (auto each = m_notes.rbegin(); each != m_notes.rend(); ++each)
				if (each->editable && listed(each->pitch) && shownPitch(*each) == m_noteMenuAt.second &&
					m_noteMenuAt.first >= static_cast<double>(each->start) &&
					m_noteMenuAt.first < static_cast<double>(each->start + each->length))
				{
					pressed = &*each;
					break;
				}
		if (pressed != nullptr)
		{
			if (pressed->editable && listed(pressed->pitch))
			{
				m_noteMenuNote = {pressed->part, pressed->id};
				if (selected(*pressed))
				{
					for (const Note* each : selectedNotes())
						m_noteMenuTarget.emplace_back(each->part, each->id);
				}
				else
				{
					m_noteMenuTarget.emplace_back(pressed->part, pressed->id);
				}
			}
		}
		else
		{
			for (const Note* each : selectedNotes())
				m_noteMenuTarget.emplace_back(each->part, each->id);
		}
		renderNoteMenu();
	}

	std::vector<const KeyEditor::Note*> KeyEditor::noteMenuNotes() const
	{
		std::vector<const Note*> notes;
		for (const auto& [part, id] : m_noteMenuTarget)
			if (const Note* found = note(part, id); found != nullptr && found->editable && listed(found->pitch))
				notes.push_back(found);
		std::stable_sort(notes.begin(), notes.end(),
			[](const Note* a, const Note* b) { return std::tie(a->start, a->pitch) < std::tie(b->start, b->pitch); });
		return notes;
	}

	const KeyEditor::Part* KeyEditor::pastePart() const
	{
		return partAt(m_lanes->cursorTicks());
	}

	void KeyEditor::renderNoteMenu()
	{
		const Rml::Element* menu = m_noteMenu.get();
		if (menu == nullptr)
			return;
		if (Rml::Element* submenu = m_noteArticulations.get())
		{
			const std::vector<const Note*> notes = noteMenuNotes();
			const Json* map = notes.empty() ? nullptr : articulationMap(*notes.front());
			std::string items;
			if (map == nullptr)
			{
				items =
					R"(<menuitem disabled data-i18n="keyEditorMenu.noArticulationMap">No Articulation Map</menuitem>)";
			}
			else
			{
				const std::vector<std::string> checked = notes.front()->articulations;
				for (const Json& articulation : map->at("articulations"))
				{
					if (articulation.at("type") != "attribute")
						continue;
					const std::string name = articulation.at("name").get<std::string>();
					const std::string encoded = Rml::StringUtilities::EncodeRml(name);
					items.append(
						R"(<menuitem type="toggle" note-action="articulation" data-i18n-user="" articulation=")");
					items.append(encoded);
					items.append(
						std::find(checked.begin(), checked.end(), name) != checked.end() ? R"(" checked>)" : R"(">)");
					items.append(encoded);
					items.append("</menuitem>");
				}
				if (items.empty())
				{
					items =
						R"(<menuitem disabled data-i18n="keyEditorMenu.noArticulations">No Articulations</menuitem>)";
				}
			}
			submenu->SetInnerRML(items);
			localize(*submenu, m_strings);
		}
		updateNoteMenu();
	}

	void KeyEditor::updatePasteItem()
	{
		// The project cursor moves with every playback frame: touch the menu only when Paste can run or not.
		const bool canPasteNow = canPasteNotes();
		if (canPasteNow == m_pasteEnabled || m_noteMenu == nullptr)
			return;
		m_pasteEnabled = canPasteNow;
		if (Rml::Element* item = m_noteMenu->QuerySelector("menuitem[note-action=paste]"))
		{
			if (canPasteNow)
				item->RemoveAttribute("disabled");
			else
				item->SetAttribute("disabled", "");
		}
	}

	void KeyEditor::updateNoteMenu()
	{
		Rml::Element* menu = m_noteMenu.get();
		if (menu == nullptr)
			return;
		const std::vector<const Note*> notes = noteMenuNotes();
		const bool editable = !notes.empty();
		bool anyMuted = false;
		bool anyUnmuted = false;
		for (const Note* note : notes)
		{
			if (note->mute)
				anyMuted = true;
			else
				anyUnmuted = true;
		}
		const bool canPasteNow = canPasteNotes();
		m_pasteEnabled = canPasteNow;
		Rml::ElementList items;
		menu->QuerySelectorAll(items, "menuitem[note-action]");
		for (Rml::Element* item : items)
		{
			const std::string action = attribute(*item, "note-action");
			bool enabled = false;
			if (action == "cut" || action == "copy" || action == "delete" || action == "quantize" ||
				action == "articulation")
			{
				enabled = editable;
			}
			else if (action == "paste")
			{
				enabled = canPasteNow;
			}
			else if (action == "mute")
			{
				enabled = editable && anyUnmuted;
			}
			else if (action == "unmute")
			{
				enabled = editable && anyMuted;
			}
			else if (action == "transpose")
			{
				const int semitones = std::stoi(attribute(*item, "semitones"));
				enabled = editable;
				for (const Note* note : notes)
					if (note->pitch + semitones < 0 || note->pitch + semitones >= g_pitches)
					{
						enabled = false;
						break;
					}
			}
			else if (action == "editExpression" || action == "convertToNoteExpression")
			{
				enabled = editable && !m_drum;
			}
			if (enabled)
			{
				item->RemoveAttribute("disabled");
			}
			else
			{
				item->SetAttribute("disabled", "");
			}
		}
		if (const Rml::Element* submenu = m_noteArticulations.get())
		{
			for (int i = 0; i < submenu->GetNumChildren(); ++i)
			{
				Rml::Element* item = submenu->GetChild(i);
				if (item == nullptr || !item->HasAttribute("note-action"))
					continue;
				if (editable)
				{
					item->RemoveAttribute("disabled");
				}
				else
				{
					item->SetAttribute("disabled", "");
				}
			}
		}
	}

	void KeyEditor::noteMenuAction(const std::string& action, const std::string& value)
	{
		const std::vector<const Note*> notes = noteMenuNotes();
		if (action == "paste")
		{
			pasteNotes();
			return;
		}
		if (notes.empty())
			return;
		if (action == "cut")
		{
			cutNotes(notes);
		}
		else if (action == "copy")
		{
			m_expressionClipboard.clear();
			m_binding.send("note.copy", {{"copies", copyList(notes)}});
		}
		else if (action == "delete")
		{
			removeNotes(notes);
		}
		else if (action == "mute" || action == "unmute")
		{
			setNotesMute(notes, [action](const Note&) { return action == "mute"; });
		}
		else if (action == "quantize")
		{
			std::map<uint64_t, Json> byPart;
			for (const Note* note : notes)
				byPart[note->part].push_back(note->id);
			Json commands = Json::array();
			for (auto& [part, ids] : byPart)
				commands.push_back(
					{{"command", "quantize.apply"}, {"parameters", {{"part", part}, {"notes", std::move(ids)}}}});
			edit(m_strings.text("undo.quantize"), std::move(commands));
		}
		else if (action == "transpose")
		{
			transposeNotes(notes, std::stoi(value));
		}
		else if (action == "editExpression")
		{
			if (m_drum)
				return;
			m_expressionTarget.clear();
			for (const Note* note : notes)
				m_expressionTarget.emplace_back(note->part, note->id);
			m_expressionNote = m_noteMenuNote &&
					std::find(m_expressionTarget.begin(), m_expressionTarget.end(), m_noteMenuNote.value()) !=
						m_expressionTarget.end()
				? *m_noteMenuNote
				: m_expressionTarget.front();
			m_expressionOpen = true;
			renderExpression();
		}
		else if (action == "convertToNoteExpression")
		{
			if (m_drum)
				return;
			std::set<uint64_t> parts;
			for (const Note* note : notes)
				parts.insert(note->part);
			Json commands = Json::array();
			for (const uint64_t part : parts)
				commands.push_back({{"command", "noteExpression.convert"}, {"parameters", {{"part", part}}}});
			edit(m_strings.text("undo.convertToNoteExpression"), std::move(commands));
		}
		else if (action == "articulation")
		{
			toggleAttributeOn(notes, value);
		}
	}

	// Edits on the info line go to every selected note, relative to the first one's value; the channel is the same
	// for all.
	void KeyEditor::editInfo(const std::string& field, const std::string& text)
	{
		if (field == "curveType")
		{
			// Curve Type on the info line (p. 1181): the selected controller events that can curve take it, also
			// several at once, in one undo step.
			if (m_infoShowing || (text != "step" && text != "ramp") || !m_project.contains("midiParts"))
				return;
			std::map<uint64_t, Json> changes;
			for (const Json& selected : m_view.value("controllerSelection", Json::array()))
			{
				const uint64_t partId = selected.at("part").get<uint64_t>();
				const uint64_t controllerId = selected.at("controller").get<uint64_t>();
				const Json* event = nullptr;
				for (const Json& part : m_project.at("midiParts"))
					if (part.at("id") == partId)
						for (const Json& each : part.at("controllers"))
							if (each.at("id") == controllerId)
								event = &each;
				if (event == nullptr || !controllerTypeCanCurve(event->at("type").get<std::string>()))
					continue;
				if (event->value("curve", std::string("step")) == text)
					continue;
				changes[partId].push_back({{"id", controllerId}, {"curve", text}});
			}
			if (changes.empty())
				return;
			Json commands = Json::array();
			for (auto& [part, items] : changes)
				commands.push_back(
					{{"command", "controller.set"}, {"parameters", {{"part", part}, {"controllers", items}}}});
			edit(m_strings.text("undo.changeControllers"), std::move(commands));
			return;
		}
		const std::vector<const Note*> notes = selectedNotes();
		if (notes.empty())
			return;
		if (field == "articulations")
		{
			// The Articulations field (#1112, p. 1290): the attributes typed, names separated by commas, for every
			// selected note; empty clears them.
			const std::vector<std::string> names = splitNames(text);
			std::map<uint64_t, Json> changes;
			for (const Note* note : notes)
			{
				Json change = noteChange(note->id);
				change["articulations"] = names;
				changes[note->part].push_back(change);
			}
			Json commands = Json::array();
			for (auto& [part, items] : changes)
				commands.push_back({{"command", "note.set"}, {"parameters", {{"part", part}, {"notes", items}}}});
			edit(m_strings.text("undo.changeNotes"), std::move(commands));
			return;
		}
		if (field == "lyric")
		{
			enterLyrics(*notes.front(), text);
			return;
		}
		if (field == "voice")
		{
			if (m_infoShowing)
				return;
			const int voice = static_cast<int>(std::strtol(text.c_str(), nullptr, 10));
			std::map<uint64_t, Json> changes;
			for (const Note* note : notes)
				if (note->voice != voice)
				{
					Json change = noteChange(note->id);
					change["voice"] = voice;
					changes[note->part].push_back(std::move(change));
				}
			Json commands = Json::array();
			for (auto& [part, items] : changes)
				commands.push_back({{"command", "note.set"}, {"parameters", {{"part", part}, {"notes", items}}}});
			if (!commands.empty())
				edit(m_strings.text("undo.changeNotes"), std::move(commands));
			return;
		}
		const Note& first = *notes.front();
		const TimeContext time = projectTime(m_project, m_userFramesPerSecond);
		const TimeFormat format = editorTimeFormat(m_view, m_project); // the ruler's format (pp. 1132, 1199)
		const double start = time.tempo.toSeconds(first.start);
		std::optional<int64_t> delta;
		const char* key = nullptr;
		if (field == "start" || field == "end")
		{
			if (const std::optional<double> seconds = parseTime(format, text, time))
			{
				const int64_t typed = time.tempo.toTicks(*seconds);
				delta = typed - (field == "start" ? first.start : first.start + first.length);
				key = field == "start" ? "position" : "length";
			}
		}
		else if (field == "length")
		{
			if (const std::optional<double> seconds = parseLength(format, text, start, time))
			{
				delta = time.tempo.toTicks(start + *seconds) - first.start - first.length;
				key = "length";
			}
		}
		else
		{
			// A number, or for the pitch a name such as C3.
			int value = 0;
			try
			{
				value = std::stoi(text);
			}
			catch (const std::exception&)
			{
				bool named = false;
				for (int pitch = 0; field == "pitch" && pitch < g_pitches && !named; ++pitch)
					if (engine::midi::pitchName(pitch) == text)
					{
						value = pitch;
						named = true;
					}
				if (!named)
					return;
			}
			if (field == "pitch")
			{
				delta = value - first.pitch;
				key = "pitch";
			}
			else if (field == "velocity" || field == "releaseVelocity")
			{
				delta = value -
					std::lround(
						field == "velocity" ? first.velocity * g_maxVelocity : first.releaseVelocity * g_maxVelocity);
				key = field == "velocity" ? "velocity" : "releaseVelocity";
			}
			else if (field == "channel")
			{
				delta = value - 1;
				key = "channel";
			}
		}
		if (!delta || key == nullptr)
			return;
		const auto partStart = [this](uint64_t id)
		{
			for (const Part& part : m_parts)
				if (part.id == id)
					return part.start;
			return int64_t{0};
		};
		// A start before a note's part's start moves the notes only as far as that.
		if (std::string(key) == "position")
			for (const Note* note : notes)
				delta = std::max(*delta, partStart(note->part) - note->start);
		std::map<uint64_t, Json> changes;
		for (const Note* note : notes)
		{
			Json change = noteChange(note->id);
			const std::string name = key;
			if (name == "position")
				change["position"] = note->start + *delta - partStart(note->part);
			else if (name == "length")
				change["length"] = std::max<int64_t>(note->length + *delta, 1);
			else if (name == "pitch")
				change["pitch"] = std::clamp<int64_t>(note->pitch + *delta, 0, g_pitches - 1);
			else if (name == "channel")
				change["channel"] = std::clamp<int64_t>(*delta, 0, 15);
			else
				change[name] = std::clamp((name == "velocity" ? note->velocity : note->releaseVelocity) +
						(static_cast<double>(*delta) / g_maxVelocity),
					0.0, 1.0);
			changes[note->part].push_back(change);
		}
		Json commands = Json::array();
		for (auto& [part, items] : changes)
			commands.push_back({{"command", "note.set"}, {"parameters", {{"part", part}, {"notes", items}}}});
		edit(m_strings.text("undo.changeNotes"), std::move(commands));
	}

	// The Lyric field (#1860): the text typed goes over the notes of the first's part from the first one on, a syllable
	// each (lyrics.enter), and the selection moves to the note after the last, so that typing goes on there. No text
	// takes the first note's syllable away and keeps its language and pronunciation (lyrics.set with empty text).
	void KeyEditor::enterLyrics(const Note& first, const std::string& text)
	{
		if (text == first.lyric)
			return;
		const bool blank = text.find_first_not_of(" \t") == std::string::npos;
		if (blank)
		{
			m_binding.send("lyrics.set", {{"part", first.part}, {"lyrics", {{{"note", first.id}, {"text", ""}}}}});
			return;
		}
		const uint64_t part = first.part;
		m_binding.send("lyrics.enter", {{"part", part}, {"from", first.id}, {"text", text}},
			[this, part, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!result.ok())
				{
					logging::warning("The key editor cannot enter lyrics: {}", result.error);
					return;
				}
				if (!alive.expired() && result.value.at("next").is_number_unsigned())
					select({{part, result.value.at("next").get<uint64_t>()}});
			});
	}

	void KeyEditor::toolbar(Rml::Element& target)
	{
		// A click on a tool's icon lands on the svg inside the button or the toolbox's menuitem: the element with the
		// attribute is the one above it.
		if (const Rml::Element* tool = withAttribute(&target, "key-tool", m_root.get()); tool != nullptr)
		{
			if (const std::optional<KeyTool> chosen = keyToolFromName(attribute(*tool, "key-tool")))
				setTool(*chosen);
		}
		else if (const Rml::Element* item = withAttribute(&target, "note-action", nullptr);
			item != nullptr && !item->HasAttribute("disabled"))
		{
			const std::string action = attribute(*item, "note-action");
			std::string value;
			if (action == "transpose")
				value = attribute(*item, "semitones");
			else if (action == "articulation")
				value = attribute(*item, "articulation");
			noteMenuAction(action, value);
		}
		else if (target.Closest(".key-retrospective") != nullptr)
		{
			// What the active part's track got in stop mode or during playback goes into that part (p. 355).
			m_binding.send("midi.insertRetrospective",
				{{"track", m_view.value("activeTrack", uint64_t{0})},
					{"part", m_view.value("activePart", uint64_t{0})}});
		}
		else if (target.HasAttribute("semitones"))
		{
			transpose(std::stoi(attribute(target, "semitones")));
		}
		else if (const Rml::Element* input = withAttribute(&target, "setting", m_root.get()); input != nullptr)
		{
			const std::string setting = attribute(*input, "setting");
			setView({{setting, !m_view.value(setting, false)}});
		}
		else if (target.HasAttribute("solo-mode"))
		{
			setView({{"soloEditorMode", attribute(target, "solo-mode")}});
		}
		else if (target.HasAttribute("length"))
		{
			setView({{"lengthQuantize", attribute(target, "length")}});
		}
		else if (target.HasAttribute("expression-type"))
		{
			setView({{"expressionType", attribute(target, "expression-type")}});
		}
		else if (target.HasAttribute("event-colors"))
		{
			setView({{"eventColors", attribute(target, "event-colors")}});
		}
		else if (target.HasAttribute("event-colors-setup") && !target.HasAttribute("disabled"))
		{
			openColorsSetup();
		}
		else if (target.HasAttribute("grid-type"))
		{
			setView({{"gridType", attribute(target, "grid-type")}});
		}
		else if (target.HasAttribute("visible-sounds") && !target.HasAttribute("disabled"))
		{
			const std::string shown = attribute(target, "visible-sounds");
			setView({{"visibleSounds", m_view.value("visibleSounds", std::string("all")) == shown ? "all" : shown}});
		}
		else if (target.HasAttribute("name-list"))
		{
			if (const Json track = m_view.value("activeTrack", Json(0)); track != 0)
				m_binding.send("track.set", {{"track", track}, {"nameList", attribute(target, "name-list")}});
		}
		else if (target.HasAttribute("line-mode"))
		{
			m_lineMode = attribute(target, "line-mode");
			setTool(KeyTool::Line);
		}
		else if (target.HasAttribute("sizing"))
		{
			m_stretch = attribute(target, "sizing") == "timeStretch";
			setTool(KeyTool::ObjectSelection);
		}
		else if (target.HasAttribute("drum-map") || target.HasAttribute("drum-map-action"))
		{
			drumMapMenu(target);
		}
		else if (target.HasAttribute("articulation") && target.GetTagName() == "menuitem")
		{
			chooseAttribute(attribute(target, "articulation"));
		}
		else if (target.IsClassSet("drum-sound-mute"))
		{
			const Json* map = activeMap();
			if (const Rml::Element* row = withAttribute(&target, "pitch", m_root.get());
				map != nullptr && row != nullptr)
			{
				const int pitch = std::stoi(attribute(*row, "pitch"));
				const bool mute = map->at("sounds").at(static_cast<size_t>(pitch)).at("mute").get<bool>();
				m_binding.send(
					"drumMap.set", {{"map", map->at("id")}, {"sounds", {{{"pitch", pitch}, {"mute", !mute}}}}});
			}
		}
	}

	void KeyEditor::ProcessEvent(Rml::Event& event)
	{
		Rml::Element* target = event.GetTargetElement();
		if (target == nullptr || m_view.empty())
			return;
		switch (event.GetId())
		{
		case Rml::EventId::Mousedown:
		{
			const int button = event.GetParameter("button", 0);
			if (event.GetCurrentElement() == m_document.get())
			{
				// A gesture whose release never came, as when the window lost the focus before the mouse moved, ends
				// without its effect at the next press anywhere in the document, before the press reaches its target.
				// The drawn note it takes out stays alive in m_removedDrawn, also when it is the press's target.
				if (button == 0)
					cancelGesture();
				break;
			}
			if (button == 1)
			{
				rightPress(event);
				break;
			}
			if (button != 0)
				break;
			m_dragged = false;
			press(event);
			dragDuringGesture();
			break;
		}
		case Rml::EventId::Mouseover:
			// RmlUi refreshes the hover chain when elements move under a resting mouse, sending mouseout and mouseover
			// without a mousemove: the highlight follows the row now under the mouse.
			showMousePitch(
				pitchUnder(target, event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F)));
			break;
		case Rml::EventId::Mousemove:
		{
			m_mouseX = event.GetParameter("mouse_x", 0.0F);
			const float mouseY = event.GetParameter("mouse_y", 0.0F);
			showMousePitch(pitchUnder(target, m_mouseX, mouseY));
			showPointer(*target, m_mouseX, heldModifiers(event));
			drag(event);
			break;
		}
		case Rml::EventId::Mousescroll:
			wheel(event);
			break;
		case Rml::EventId::Keydown:
		case Rml::EventId::Keyup:
			// The key's target is the focus; the pointer is for the element under the mouse.
			if (Rml::Context* context = m_root.get()->GetContext())
				if (Rml::Element* hovered = context->GetHoverElement())
					showPointer(*hovered, m_mouseX, heldModifiers(event));
			break;
		case Rml::EventId::Drag:
			m_dragged = true;
			// The draws, the line tool's, the expression editor's and the keyboard's drag, the selection rectangle and
			// the trim line follow the mouse wherever it is, also outside the window, where the platform captures it
			// while the button is held but nothing is hovered; in the editor the root's mousemove computes the same
			// absolute state, so both are harmless.
			if (m_gesture == Gesture::ZoomScroll || m_gesture == Gesture::HorizontalScroll ||
				m_gesture == Gesture::Draw || m_gesture == Gesture::Expression ||
				m_gesture == Gesture::ExpressionSelect || m_gesture == Gesture::ExpressionMove ||
				m_gesture == Gesture::ExpressionSmart || m_gesture == Gesture::Select || m_gesture == Gesture::Trim ||
				m_gesture == Gesture::Line || m_gesture == Gesture::Range)
				drag(event);
			break;
		case Rml::EventId::Mouseup:
			// A key's pitch ends wherever the mouse is released; the document hears that, the root only within.
			sound(std::nullopt);
			if (Rml::Element* velocity = m_root.get()->QuerySelector(".key-editor-velocity"))
				velocity->SetClass("off", true);
			// The drum sound list's drag has no drag element, so no dragend: it ends at the mouseup wherever it is.
			if (event.GetCurrentElement() == m_root.get() || m_gesture == Gesture::SoundOrder)
			{
				release(event);
				dragDuringGesture();
			}
			break;
		case Rml::EventId::Dragend:
			// After the mouseup, if there was one: a gesture still going on was released outside the editor, also
			// outside the window, where no element hears the mouseup.
			if (m_gesture != Gesture::None)
			{
				releaseOutside(event);
				dragDuringGesture();
			}
			break;
		case Rml::EventId::Mouseout:
			showMousePitch(-1);
			// The mouse leaving the window ends the pitch too: the button going up out there sends no mouseup. A
			// gesture whose drag never started, as when the window lost the focus before the mouse moved (#1191), gets
			// no dragend either: it ends here without its effect, so that its notes don't follow the mouse back
			// (#1756). Dragged out of the window, the drag events came first.
			if (target == m_document.get())
			{
				sound(std::nullopt);
				if (!m_dragged)
					cancelGesture();
			}
			break;
		case Rml::EventId::Dblclick:
			doubleClick(event);
			dragDuringGesture();
			break;
		case Rml::EventId::Click:
			if (target->HasAttribute("ruler-time-format"))
			{
				setTimeFormat(attribute(*target, "ruler-time-format"),
					event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0);
			}
			else if (withAttribute(target, "link-cursors", m_root.get()) != nullptr)
			{
				if (!m_view.value("trackLoop", false) && m_linkToggle)
					m_linkToggle();
			}
			else if (target->HasAttribute("click-emphasis"))
			{
				// Use Metronome Click Pattern Level for Grid Line Emphasis (reference manual p. 320).
				m_binding.send("snap.set", {{"clickPatternEmphasis", !m_snapSettings.clickPatternEmphasis}});
			}
			else if (target->HasAttribute("auto-scroll"))
			{
				chooseAutoScroll(attribute(*target, "auto-scroll"));
			}
			else
			{
				toolbar(*target);
			}
			break;
		case Rml::EventId::Change:
			if (target->HasAttribute("loop-field"))
			{
				if (std::optional<Json> loop =
						typedTrackLoop(attribute(*target, "loop-field"), event.GetParameter<Rml::String>("value", ""),
							m_view, m_project, projectTime(m_project, m_userFramesPerSecond)))
					setView(std::move(*loop));
				break;
			}
			if (target->HasAttribute("field"))
				editInfo(attribute(*target, "field"), event.GetParameter<Rml::String>("value", ""));
			else if (const Rml::Element* row = withAttribute(target, "pitch", m_root.get());
				row != nullptr && target->HasAttribute("sound-field"))
				editSound(std::stoi(attribute(*row, "pitch")), attribute(*target, "sound-field"),
					event.GetParameter<Rml::String>("value", ""));
			else if (target->GetId() == "key-insert-velocity")
				setView({{"insertVelocity",
					std::clamp(event.GetParameter<float>("value", 100.0F) / g_maxVelocity, 0.0, 1.0)}});
			break;
		default:
			break;
		}
	}

	void KeyEditor::press(Rml::Event& event)
	{
		// The document's mousedown in the capture phase (ProcessEvent) has ended a gesture whose release never came.
		Rml::Element* root = m_root.get();
		Rml::Element* target = event.GetTargetElement();
		// The horizontal scrollbar: a drag of its thumb moves the zoomed stretch; a press on its track centers the
		// thumb there first.
		const bool onThumb = withClass(target, "key-editor-hscroll-thumb", root) != nullptr;
		Rml::Element* scrollTrack = onThumb ? root->QuerySelector(".key-editor-hscroll-track")
											: withClass(target, "key-editor-hscroll-track", root);
		if (scrollTrack != nullptr && !m_range && m_to - m_from < m_baseTo - m_baseFrom)
		{
			const Rml::Vector2f origin = scrollTrack->GetAbsoluteOffset(Rml::BoxArea::Border);
			const float width = scrollTrack->GetBox().GetSize(Rml::BoxArea::Border).x;
			const float mouseX = event.GetParameter("mouse_x", 0.0F);
			m_pressedX = mouseX;
			m_pressed.reset();
			if (!onThumb && width > 0.0F)
			{
				const int64_t length = m_to - m_from;
				const auto whole = static_cast<double>(m_baseTo - m_baseFrom);
				const double fraction = static_cast<double>(mouseX - origin.x) / static_cast<double>(width);
				const int64_t from = m_baseFrom +
					static_cast<int64_t>(std::llround((fraction * whole) - (static_cast<double>(length) * 0.5)));
				showRange(static_cast<double>(from), 0.0, static_cast<double>(length));
			}
			m_hscrollFrom = m_from;
			m_gesture = Gesture::HorizontalScroll;
			return;
		}
		// The keyboard's left part (p. 1261): a press plays the pitch under it as a key does, and a drag zooms the
		// pitches and scrolls the note display.
		if (!m_drum && target->IsClassSet("key-editor-keys-zoom"))
		{
			const Rml::Vector2f origin = target->GetAbsoluteOffset(Rml::BoxArea::Border);
			const float high = target->GetBox().GetSize(Rml::BoxArea::Border).y;
			const float y = event.GetParameter("mouse_y", 0.0F) - origin.y;
			const int row =
				std::clamp(static_cast<int>(std::floor(y / std::max(high, 1.0F) * g_pitches)), 0, g_pitches - 1);
			sound(m_order.at(static_cast<size_t>(row)));
			Rml::Element* body = root->QuerySelector(".key-editor-body");
			m_gesture = Gesture::ZoomScroll;
			m_zoomDrag = false;
			m_pressed.reset(); // a note an earlier press remembered must not resize on this gesture's release
			m_pressedX = event.GetParameter("mouse_x", 0.0F);
			m_pressedY = event.GetParameter("mouse_y", 0.0F);
			setPitchZoom(m_pitchZoom); // the zoom scales the style sheet's row height as it is now (#1369, #1547)
			m_zoomStart = m_pitchZoom;
			m_scrollStart = body != nullptr ? body->GetScrollTop() : 0.0F;
			return;
		}
		if (const Rml::Element* key = withAttribute(target, "pitch", root);
			!m_drum && key != nullptr && key->IsClassSet("key-editor-key"))
		{
			sound(std::stoi(attribute(*key, "pitch")));
			return;
		}
		if (withClass(target, "key-editor-grid", root) != nullptr ||
			withClass(target, "controller-lane-area", root) != nullptr)
			suspendAutoScroll();
		// A click on a drum sound's pitch auditions it as the track's map plays the sound (#882, p. 1236).
		// With a map and all sounds shown (Pitch Visibility off), a drag from there moves the sound in the list's order
		// (p. 1234).
		if (const Rml::Element* row = withAttribute(target, "pitch", root);
			m_drum && row != nullptr && target->IsClassSet("drum-sound-pitch"))
		{
			m_orderPitch = std::stoi(attribute(*row, "pitch"));
			sound(m_orderPitch);
			if (activeMap() != nullptr && !m_view.value("pitchVisibility", false))
			{
				m_gesture = Gesture::SoundOrder;
				m_pressedY = event.GetParameter("mouse_y", 0.0F);
			}
			return;
		}
		const Rml::Element* area = root->QuerySelector(".key-editor-grid");
		bool inGrid = false;
		for (const Rml::Element* each = target; each != nullptr && each != root; each = each->GetParentNode())
			inGrid = inGrid || each == area;
		if (!inGrid)
			return;
		root->Focus(); // the keys go to the key commands of the editor's focus zone
		if (m_expressionOpen)
		{
			// In the expression editor the draw tool draws points (pp. 1310-1311) and the erase tool deletes them, a
			// tool of GNUbase's own until points can be selected and deleted (p. 1311); a press elsewhere in the note
			// display closes it (p. 1308).
			const Rml::Element* editor = root->QuerySelector(".key-expression-editor");
			const Rml::Element* paintArea = root->QuerySelector(".key-expression-area");
			bool inEditor = false;
			bool inArea = false;
			for (const Rml::Element* each = target; each != nullptr && each != root; each = each->GetParentNode())
			{
				inEditor = inEditor || each == editor;
				inArea = inArea || each == paintArea;
			}
			const float mouseX = event.GetParameter("mouse_x", 0.0F);
			const float mouseY = event.GetParameter("mouse_y", 0.0F);
			if (!inEditor)
			{
				m_expressionOpen = false;
				m_expressionTarget.clear();
				m_expressionSelected.clear();
				renderExpression();
			}
			else if (inArea)
			{
				m_pressedX = mouseX;
				m_pressedY = mouseY;
				m_pressShift = event.GetParameter("shift_key", 0) != 0;
				m_pressCtrl = event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0;
				m_snapOff = false;
				m_draggedTo.reset();
				m_gesture = Gesture::None;
				if (m_tool == KeyTool::Draw || m_tool == KeyTool::Erase)
				{
					m_gesture = Gesture::Expression;
					m_painted.clear();
					m_paintFrom = std::numeric_limits<int64_t>::max();
					m_paintTo = std::numeric_limits<int64_t>::min();
					paint(event);
				}
				else if (m_tool == KeyTool::ObjectSelection)
				{
					// A point at the border of the range comes before the smart controls there (p. 1310).
					if (const std::optional<ExpressionPointKey> point = expressionPointAt(mouseX, mouseY))
					{
						if (m_pressShift)
						{
							m_expressionSelected.insert(*point);
							renderExpression();
							return;
						}
						if (m_expressionSelected.count(*point) == 0)
						{
							m_expressionSelected.clear();
							m_expressionSelected.insert(*point);
						}
						for (const Note* note : expressionNotes())
							if (note->part == std::get<0>(*point) && note->id == std::get<1>(*point))
							{
								m_expressionAnchor = note->start + std::get<2>(*point);
								break;
							}
						m_expressionConstrain = false;
						m_gesture = Gesture::ExpressionMove;
						renderExpression();
						return;
					}
					const ExpressionBox box = expressionBox();
					const ExpressionSmart smart =
						expressionSmartAt(mouseX, mouseY, box, event.GetParameter("alt_key", 0) != 0);
					if (smart != ExpressionSmart::None)
					{
						m_expressionSmart = smart;
						m_gesture = Gesture::ExpressionSmart;
						return;
					}
					if (!m_pressShift && !m_pressCtrl)
						m_expressionSelected.clear();
					m_gesture = Gesture::ExpressionSelect;
					renderExpression();
				}
			}
			return;
		}
		const bool shift = event.GetParameter("shift_key", 0) != 0;
		const bool ctrl = event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0;
		m_pressedAt = at(event);
		m_pressedX = event.GetParameter("mouse_x", 0.0F);
		m_pressedY = event.GetParameter("mouse_y", 0.0F);
		m_snapOff = snapOff(ctrl);
		m_copy = false;
		m_pressShift = shift;
		m_pressCtrl = ctrl;
		m_gesture = Gesture::None;
		const Note* pressed = noteOf(target);
		if (pressed != nullptr && !pressed->editable)
			pressed = nullptr;
		m_pressed.reset();
		m_draggedTo.reset();
		if (pressed != nullptr)
			m_pressed = *pressed;
		const auto ticks = m_pressedAt.first;
		switch (m_tool)
		{
		case KeyTool::ObjectSelection:
			if (pressed == nullptr)
			{
				// A click in the empty grid deselects; with step input on it moves the step input cursor (p. 1220). A
				// drag from there draws the selection rectangle.
				if (!shift && !ctrl)
					select({});
				if (m_view.value("stepInput", false))
					setView({{"stepPosition", std::max<int64_t>(snap(ticks, false), 0)}});
				m_gesture = Gesture::Select;
				return;
			}
			if (shift || ctrl)
			{
				std::vector<std::pair<uint64_t, uint64_t>> notes = m_selection;
				const auto found = std::find(notes.begin(), notes.end(), std::make_pair(pressed->part, pressed->id));
				if (found != notes.end())
					notes.erase(found);
				else
					notes.emplace_back(pressed->part, pressed->id);
				select(std::move(notes));
				return;
			}
			// Near an end the press resizes, elsewhere it moves (pp. 1213-1214); Acoustic Feedback plays the note.
			// With Alt (Opt) the move copies the notes (p. 1141).
			m_gesture = edgeGesture(target, event.GetParameter("mouse_x", 0.0F));
			m_copy = m_gesture == Gesture::Move && event.GetParameter("alt_key", 0) != 0;
			if (m_view.value("acousticFeedback", false))
				sound(shownPitch(*pressed)); // as it plays, also with Indicate Transpositions
			if (!selected(*pressed))
				select({{pressed->part, pressed->id}});
			return;
		case KeyTool::Draw:
		{
			// A click draws a note of the length quantize's length, a drag a multiple of it (p. 1212). The drumstick
			// deletes the note clicked, and with Show Note Length resizes it at its ends instead (p. 1242).
			if (pressed != nullptr && m_drum)
			{
				const Gesture edge =
					diamonds() ? Gesture::Move : edgeGesture(target, event.GetParameter("mouse_x", 0.0F));
				m_gesture = edge == Gesture::Move ? Gesture::Erase : edge;
				if (m_gesture != Gesture::Erase && !selected(*pressed))
					select({{pressed->part, pressed->id}});
			}
			if (pressed == nullptr)
				startDraw(ticks);
			return;
		}
		case KeyTool::Erase:
			if (pressed != nullptr)
				edit(m_strings.text("undo.removeNotes"),
					Json::array({{{"command", "note.remove"},
						{"parameters", {{"part", pressed->part}, {"notes", Json::array({pressed->id})}}}}}));
			return;
		case KeyTool::Trim: // the release trims
			m_gesture = Gesture::Trim;
			return;
		case KeyTool::Split:
		{
			// Splits the note at the snapped position; a selected one splits every selected note there (p. 1215).
			if (pressed == nullptr)
				return;
			const int64_t cut = snap(ticks, m_snapOff);
			std::vector<const Note*> notes = {pressed};
			if (selected(*pressed))
				notes = selectedNotes();
			// note.split per part, which gives the rests the notes' values and expression from the cut on.
			Json commands = Json::array();
			for (const Part& part : m_parts)
			{
				Json ids = Json::array();
				for (const Note* each : notes)
					if (each->part == part.id && cut > each->start && cut < each->start + each->length)
						ids.push_back(each->id);
				if (!ids.empty())
					commands.push_back({{"command", "note.split"},
						{"parameters", {{"part", part.id}, {"notes", ids}, {"position", cut - part.start}}}});
			}
			edit(m_strings.text("undo.splitNotes"), std::move(commands));
			return;
		}
		case KeyTool::Line:
			startLine(ticks);
			return;
		case KeyTool::Mute:
			// A click mutes or unmutes the note, a drag from the empty grid the notes its rectangle touches
			// (p. 1139).
			if (pressed != nullptr)
				toggleMute({pressed});
			else
				m_gesture = Gesture::Select;
			return;
		case KeyTool::RangeSelection:
			// A drag in the grid makes the selection range, a time range across the note display (pp. 285-289); a
			// click defines its start, of length zero.
			m_gesture = Gesture::Range;
			return;
		case KeyTool::Zoom:
		{
			// The zoom tool zooms in by 2 around the click, with Alt (Opt) out (pp. 101, 1193), horizontally only.
			const double at = ticks;
			zoomAround(event.GetParameter("alt_key", 0) != 0 ? 2.0 : 0.5, at, axisFraction(at, m_from, m_to, m_tempo));
			return;
		}
		case KeyTool::TimeWarp:
			// The drag warps: the musical position pressed plays where the mouse is released (pp. 1193, 1465-1466).
			m_gesture = Gesture::TimeWarp;
			m_warpFrom = snap(ticks, m_snapOff);
			return;
		case KeyTool::Glue:
		{
			// Glues the note to the next one of its pitch in its part; the first one's values stay (p. 1215), and the
			// next one's expression joins its own.
			if (pressed == nullptr)
				return;
			const Note* next = nullptr;
			for (const Note& each : m_notes)
				if (each.part == pressed->part && each.pitch == pressed->pitch && each.start > pressed->start &&
					(next == nullptr || each.start < next->start))
					next = &each;
			if (next == nullptr)
				return;
			edit(m_strings.text("undo.glueNotes"),
				Json::array({{{"command", "note.glue"},
					{"parameters", {{"part", pressed->part}, {"note", pressed->id}, {"next", next->id}}}}}));
			return;
		}
		}
	}

	KeyEditor::Gesture KeyEditor::edgeGesture(Rml::Element* target, float mouseX) const
	{
		const Rml::Element* root = m_root.get();
		Rml::Element* box = withAttribute(target, "note", root);
		if (box == nullptr)
			return Gesture::Move;
		const float ratio =
			root->GetContext() != nullptr ? root->GetContext()->GetDensityIndependentPixelRatio() : 1.0F;
		const Rml::Vector2f origin = box->GetAbsoluteOffset(Rml::BoxArea::Border);
		const float width = box->GetBox().GetSize(Rml::BoxArea::Border).x;
		const float x = mouseX - origin.x;
		const float edge = g_edge * ratio;
		if (width > 3 * edge && x >= width - edge)
			return Gesture::ResizeEnd;
		if (width > 3 * edge && x <= edge)
			return Gesture::ResizeStart;
		return Gesture::Move;
	}

	int KeyEditor::pitchUnder(const Rml::Element* target, float mouseX, float mouseY) const
	{
		Rml::Element* root = m_root.get();
		if (m_drum || root == nullptr || target == nullptr || m_order.empty())
			return -1;
		const Rml::Element* grid = root->QuerySelector(".key-editor-grid");
		bool inside = false;
		for (const Rml::Element* element = target; element != nullptr && element != root;
			element = element->GetParentNode())
			inside = inside || element == grid;
		return inside ? at(mouseX, mouseY).second : -1;
	}

	void KeyEditor::showMousePitch(int pitch)
	{
		if (pitch == m_mousePitch)
			return;
		m_mousePitch = pitch;
		applyMousePitch();
	}

	void KeyEditor::applyMousePitch()
	{
		Rml::Element* keys = m_keys.get();
		if (keys == nullptr)
			if (Rml::Element* root = m_root.get())
				keys = root->QuerySelector(".key-editor-keys");
		if (keys == nullptr)
			return;
		Rml::ElementList shown;
		keys->QuerySelectorAll(shown, ".key-editor-key.mouse-pitch");
		for (Rml::Element* key : shown)
			key->SetClass("mouse-pitch", false);
		if (m_mousePitch < 0 || m_mousePitch >= g_pitches)
			return;
		if (Rml::Element* key = keys->QuerySelector(".key-editor-key[pitch=\"" + std::to_string(m_mousePitch) + "\"]"))
			key->SetClass("mouse-pitch", true);
	}

	void KeyEditor::showPointer(Rml::Element& target, float mouseX, HeldModifiers keys)
	{
		Rml::Element* root = m_root.get();
		Rml::Element* grid = root != nullptr ? root->QuerySelector(".key-editor-grid") : nullptr;
		if (grid == nullptr || m_gesture != Gesture::None)
			return;
		// As press decides: the object selection tool resizes unless Shift or Ctrl (Cmd) adds the note to the
		// selection, the drumstick resizes with Show Note Length.
		const Note* note = grid->Contains(&target) ? noteOf(&target) : nullptr;
		const bool adds = keys.shift || keys.ctrl;
		const bool resizes = note != nullptr && note->editable && !m_expressionOpen &&
			((m_tool == KeyTool::ObjectSelection && !adds) || (m_tool == KeyTool::Draw && m_drum && !diamonds())) &&
			edgeGesture(&target, mouseX) != Gesture::Move;
		const bool copies = note != nullptr && note->editable && !m_expressionOpen && !resizes && !adds && keys.alt &&
			m_tool == KeyTool::ObjectSelection;
		const char* pointer = copies ? "copy" : "";
		setPointer(*grid, resizes ? "resize" : pointer);
	}

	void KeyEditor::startDraw(double ticks)
	{
		Rml::Element* root = m_root.get();
		const int pitch = m_pressedAt.second;
		const int64_t start = drawStart(ticks, pitch);
		if (partAt(start) == nullptr)
			return;
		m_pressedAt.first = static_cast<double>(start);
		m_drawnFrom = ticks;
		m_gesture = Gesture::Draw;
		Rml::Element* notes = root->QuerySelector(".key-editor-notes");
		Rml::ElementPtr drawn = root->GetOwnerDocument()->CreateElement("div");
		drawn->SetClass("key-note", true);
		drawn->SetClass("drum-note", diamonds());
		drawn->SetClass("drawing", true);
		Rml::Element* added = notes->AppendChild(std::move(drawn));
		m_draw = {start, lengthQuantize(m_pressedAt.second), m_pressedAt.second,
			m_view.value("insertVelocity", 100.0 / g_maxVelocity)};
		place(*added, m_draw.start, m_draw.length, m_draw.pitch);
		m_drawn = added->GetObserverPtr();
		if (m_view.value("acousticFeedback", false))
			sound(m_pressedAt.second); // until the release
	}

	void KeyEditor::removeDrawn()
	{
		if (Rml::Element* drawn = m_drawn.get(); drawn != nullptr && drawn->GetParentNode() != nullptr)
			m_removedDrawn = drawn->GetParentNode()->RemoveChild(drawn);
	}

	void KeyEditor::startLine(double ticks)
	{
		// Ctrl (Cmd) keeps the line at the press's pitch (p. 1213), so Snap stays as it is.
		m_snapOff = snapOff(false);
		const int pitch = m_pressedAt.second;
		const int64_t start = drawStart(ticks, pitch);
		const int64_t step = lengthQuantize(pitch);
		if (partAt(start) == nullptr || step <= 0)
			return;
		m_gesture = Gesture::Line;
		m_draw = {start, step, pitch, m_view.value("insertVelocity", 100.0 / g_maxVelocity)};
		m_lineRows = {{0, m_rowOf.at(static_cast<size_t>(pitch))}};
		m_lineTo = 0;
		m_line = {{start, pitch}};
		placeLine();
	}

	void KeyEditor::followLine(const Rml::Event& event)
	{
		const auto [ticks, pitch] = at(event);
		const bool ctrl = event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0;
		const int pressed = m_rowOf.at(static_cast<size_t>(m_draw.pitch));
		const int shown = m_rowOf.at(static_cast<size_t>(pitch));
		const int row = ctrl || shown < 0 ? pressed : shown;
		const Part* part = partAt(m_draw.start);
		if (part == nullptr)
			return;
		// The length quantize's step under the mouse, counted from the line's start, before it negative, within the
		// part.
		const auto steps = std::clamp(static_cast<int64_t>(std::floor((ticks - static_cast<double>(m_draw.start)) /
										  static_cast<double>(m_draw.length))),
			-((m_draw.start - part->start) / m_draw.length), (part->end - 1 - m_draw.start) / m_draw.length);
		if (m_lineMode == "paint")
		{
			// Each step the mouse goes over gets a note at its row, those it skipped between two moves the row it got
			// to.
			for (int64_t i = steps; i != m_lineTo; i += steps < m_lineTo ? 1 : -1)
				m_lineRows[i] = row;
			if (steps == m_lineTo)
				m_lineRows[steps] = row;
			m_lineTo = steps;
		}
		else
		{
			// A note every step from the press to the mouse, at the row the mode's shape has at its start, which a
			// periodic shape repeats every quantize grid (as the line tool's on the controller lanes, p. 1186).
			const int64_t first = std::min<int64_t>(steps, 0);
			const int64_t last = std::max<int64_t>(steps, 0);
			const engine::midi::LineShape shape{m_lineMode,
				{first * m_draw.length, static_cast<double>(steps < 0 ? row : pressed)},
				{last * m_draw.length, static_cast<double>(steps < 0 ? pressed : row)}, false,
				std::max<int64_t>(grid(m_draw.pitch), 1)};
			m_lineRows.clear();
			for (int64_t i = first; i <= last; ++i)
				m_lineRows[i] = static_cast<int>(std::lround(shape.at(i * m_draw.length)));
		}
		m_line.clear();
		for (const auto& [i, rowThere] : m_lineRows)
		{
			const int64_t start = m_draw.start + (i * m_draw.length);
			if (start >= part->start && start < part->end)
				m_line.emplace_back(start,
					m_order.at(static_cast<size_t>(std::clamp(rowThere, 0, static_cast<int>(m_order.size()) - 1))));
		}
	}

	void KeyEditor::placeLine()
	{
		Rml::Element* notes = m_root.get() != nullptr ? m_root.get()->QuerySelector(".key-editor-notes") : nullptr;
		if (notes == nullptr)
			return;
		// Those an earlier event took out: the event that took them out may have had one as its target.
		m_removedLine.clear();
		std::vector<Rml::Element*> shown;
		for (int i = 0; i < notes->GetNumChildren(); ++i)
			if (const Rml::Element* child = notes->GetChild(i); child->IsClassSet("drawing") && child != m_drawn.get())
				shown.push_back(notes->GetChild(i));
		std::vector<NoteDraw> drawings;
		if (m_gesture == Gesture::Line)
			for (const auto& [start, pitch] : m_line)
				drawings.push_back({start, m_draw.length, pitch});
		else if (m_gesture == Gesture::Move && m_copy)
			drawings = m_copies;
		const size_t count = drawings.size();
		while (shown.size() < count)
		{
			Rml::ElementPtr drawn = notes->GetOwnerDocument()->CreateElement("div");
			drawn->SetClass("key-note", true);
			drawn->SetClass("drum-note", diamonds());
			drawn->SetClass("drawing", true);
			shown.push_back(notes->AppendChild(std::move(drawn)));
		}
		for (size_t i = count; i < shown.size(); ++i)
			m_removedLine.push_back(notes->RemoveChild(shown[i]));
		for (size_t i = 0; i < count; ++i)
			place(*shown[i], drawings[i].start, drawings[i].length, drawings[i].pitch);
	}

	void KeyEditor::endLine()
	{
		m_gesture = Gesture::None;
		const std::vector<std::pair<int64_t, int>> line = std::move(m_line);
		m_line.clear();
		placeLine();
		if (const Part* part = partAt(m_draw.start); part != nullptr && !line.empty())
			addNotes(*part, line, m_draw.length, m_draw.velocity);
	}

	int64_t KeyEditor::drawStart(double ticks, int pitch) const
	{
		return m_snapOff ? std::llround(ticks) : gridLineBefore(m_time.signatures, ticks, grid(pitch));
	}

	KeyEditor::NoteDraw KeyEditor::noteDraw(const Rml::Event& event) const
	{
		const auto [ticks, pitch] = at(event);
		const Rml::Context* context = m_root.get()->GetContext();
		const float ratio = context != nullptr ? context->GetDensityIndependentPixelRatio() : 1.0F;
		// Up or down changes the velocity, a step of 127 per dp counted from the drag threshold once the mouse went up
		// or down that far, so that a click that slips or a drag to the right that drifts keeps Insert Velocity and
		// every value past it can be reached; with Alt the pitch instead, and the note takes the length and the grid
		// of the sound under the mouse (pp. 1212, 1241).
		const bool alt = event.GetParameter("alt_key", 0) != 0;
		NoteDraw draw{std::llround(m_pressedAt.first), 0, alt ? pitch : m_pressedAt.second,
			m_view.value("insertVelocity", 100.0 / g_maxVelocity)};
		if (draw.pitch != m_pressedAt.second)
			draw.start = drawStart(m_drawnFrom, draw.pitch);
		draw.length = lengthQuantize(draw.pitch);
		const float up = (m_pressedY - event.GetParameter("mouse_y", 0.0F)) / ratio;
		if (!alt && std::abs(up) >= g_dragThreshold)
			draw.velocity = static_cast<double>(std::clamp<int64_t>(std::lround(draw.velocity * g_maxVelocity) +
									std::lround(up - std::copysign(g_dragThreshold, up)),
								1, static_cast<int64_t>(g_maxVelocity))) /
				g_maxVelocity;
		// With Shift the note moves along. With Snap off the note is as long as it was dragged, the drumstick's only
		// with Show Note Length; else the draw tool's is as long as a multiple of the length quantize, and the
		// drumstick's repeats at every line of the grid it was dragged over.
		const double moved = ticks - m_drawnFrom;
		if (event.GetParameter("shift_key", 0) != 0)
			draw.start = snap(static_cast<double>(draw.start) + moved, m_snapOff, draw.pitch);
		else if (m_snapOff && !diamonds())
			draw.length = std::max<int64_t>(draw.length + std::llround(moved), 1);
		else if (!m_drum)
			draw.length *= std::max<int64_t>(1,
				static_cast<int64_t>(
					std::ceil((ticks - static_cast<double>(draw.start)) / static_cast<double>(draw.length))));
		else
			draw.repeatTo = static_cast<int64_t>(std::ceil(ticks));
		return draw;
	}

	// How far a move or resize goes: the pressed note's start, or its end, snapped where the mouse took it.
	int64_t KeyEditor::delta(Gesture gesture, double ticks, int rows) const
	{
		if (!m_pressed)
			return 0;
		const int64_t edge = gesture == Gesture::ResizeEnd ? m_pressed->start + m_pressed->length : m_pressed->start;
		// A note moved to another sound snaps to that sound's snap (p. 1227).
		const int to = shifted(m_pressed->pitch, rows);
		return snap(static_cast<double>(edge) + ticks - m_pressedAt.first, m_snapOff, to >= 0 ? to : m_pressed->pitch) -
			edge;
	}

	int KeyEditor::soundRowAt(float y, bool highlight)
	{
		const Rml::Element* keys = m_root.get()->QuerySelector(".key-editor-keys");
		// Only a row the body shows can be the drop row: a drag above or below the list drops on its first or last
		// visible one, not on one scrolled out of sight.
		if (Rml::Element* body = m_root.get()->QuerySelector(".key-editor-body"); body != nullptr)
		{
			const float top = body->GetAbsoluteOffset(Rml::BoxArea::Padding).y;
			y = std::clamp(y, top, top + std::max(body->GetClientHeight() - 1.0F, 0.0F));
		}
		int found = 0;
		for (int row = 0; keys != nullptr && row < keys->GetNumChildren(); ++row)
		{
			Rml::Element* child = keys->GetChild(row);
			const float top = child->GetAbsoluteOffset(Rml::BoxArea::Border).y;
			if (y >= top)
				found = row;
			child->SetClass("drop-target", false);
		}
		if (highlight && keys != nullptr && found < keys->GetNumChildren())
			keys->GetChild(found)->SetClass("drop-target", true);
		return std::min(found, std::max(static_cast<int>(m_order.size()) - 1, 0));
	}

	void KeyEditor::drag(Rml::Event& event)
	{
		if (m_gesture == Gesture::None)
			return;
		if (m_gesture == Gesture::SoundOrder)
		{
			const Rml::Context* context = m_root.get()->GetContext();
			const float ratio = context != nullptr ? context->GetDensityIndependentPixelRatio() : 1.0F;
			const float y = event.GetParameter("mouse_y", 0.0F);
			// The sound stops sounding once the press turns into a drag.
			if (std::abs(y - m_pressedY) >= g_dragThreshold * ratio)
			{
				sound(std::nullopt);
				soundRowAt(y, true);
			}
			return;
		}
		if (m_gesture == Gesture::ZoomScroll)
		{
			zoomScroll(event);
			return;
		}
		if (m_gesture == Gesture::HorizontalScroll)
		{
			dragScroll(event);
			return;
		}
		if (m_gesture == Gesture::Expression)
		{
			paint(event);
			return;
		}
		if (m_gesture == Gesture::ExpressionSelect)
		{
			expressionDragRect(event);
			return;
		}
		if (m_gesture == Gesture::ExpressionMove)
		{
			expressionMoveDrag(event);
			return;
		}
		if (m_gesture == Gesture::ExpressionSmart)
		{
			expressionSmartDrag(event);
			return;
		}
		if (m_gesture == Gesture::Draw)
		{
			if (Rml::Element* drawn = m_drawn.get())
			{
				m_draw = noteDraw(event);
				place(*drawn, m_draw.start, m_draw.length, m_draw.pitch);
				// The new notes' velocity shows beside them while dragging.
				if (Rml::Element* velocity = m_root.get()->QuerySelector(".key-editor-velocity"))
				{
					velocity->SetInnerRML(std::to_string(std::lround(m_draw.velocity * g_maxVelocity)));
					place(*velocity, m_draw.start, m_draw.length, m_draw.pitch);
					velocity->SetClass("off", false);
				}
			}
			return;
		}
		if (m_gesture == Gesture::Select)
		{
			dragRectangle(event);
			return;
		}
		if (m_gesture == Gesture::Range)
		{
			dragRange(event);
			return;
		}
		if (m_gesture == Gesture::Trim)
		{
			placeTrimLine(event);
			return;
		}
		if (m_gesture == Gesture::Line)
		{
			followLine(event);
			placeLine();
			return;
		}
		if (m_gesture == Gesture::Erase)
			return;
		m_draggedTo = std::make_pair(event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F));
		placeDragged();
	}

	void KeyEditor::placeDragged()
	{
		const bool resize = m_gesture == Gesture::ResizeStart || m_gesture == Gesture::ResizeEnd;
		const Rml::Element* notes =
			m_root.get() != nullptr ? m_root.get()->QuerySelector(".key-editor-notes") : nullptr;
		if (notes == nullptr || !m_pressed || !m_draggedTo || (m_gesture != Gesture::Move && !resize))
			return;
		// The time under the mouse now, which the release takes: an in-place editor's range can have changed since.
		const auto [ticks, pitch] = at(m_draggedTo->first, m_draggedTo->second);
		const int rows = m_gesture == Gesture::Move
			? m_rowOf.at(static_cast<size_t>(pitch)) - m_rowOf.at(static_cast<size_t>(m_pressedAt.second))
			: 0;
		const int64_t dt = delta(m_gesture, ticks, rows);
		// With Indicate Transpositions a note dragged to another time plays with the transposition there, as after the
		// release: the preview and the feedback show the pitch it lands on.
		const auto landed = [this](const Note& note, int64_t start, int pitch)
		{ return std::clamp(pitch + transposition(note.part, start), 0, g_pitches - 1); };
		// Acoustic Feedback: the pressed note at the pitch it is dragged to.
		if (const int to = shifted(m_pressed->pitch, rows);
			m_view.value("acousticFeedback", false) && m_gesture == Gesture::Move && to >= 0 && m_sounding)
			if (const int now = landed(*m_pressed, m_pressed->start + dt, to); m_sounding->second != now)
				sound(now);
		// With Sizing Applies Time Stretch the notes show where the release puts them.
		m_copies.clear();
		const engine::midi::StretchSpan span =
			stretching(m_gesture) ? timeStretch(m_gesture == Gesture::ResizeEnd, dt) : engine::midi::StretchSpan{};
		for (int i = 0; i < notes->GetNumChildren(); ++i)
		{
			Rml::Element* element = notes->GetChild(i);
			const Note* shown = noteOf(element);
			if (shown == nullptr || !selected(*shown))
				continue;
			if (stretching(m_gesture))
			{
				const int64_t start = span.unchanged() ? shown->start : span.at(shown->start);
				const int64_t length = span.unchanged()
					? shown->length
					: std::max<int64_t>(span.at(shown->start + shown->length) - start, 1);
				place(*element, start, length, landed(*shown, start, shown->pitch));
			}
			else if (m_gesture == Gesture::Move)
			{
				const int to = shifted(shown->pitch, rows);
				const NoteDraw moved{
					shown->start + dt, shown->length, landed(*shown, shown->start + dt, to >= 0 ? to : shown->pitch)};
				if (m_copy)
					m_copies.push_back(moved); // the notes themselves stay
				else
					place(*element, moved.start, moved.length, moved.pitch);
			}
			else if (m_gesture == Gesture::ResizeEnd)
			{
				place(*element, shown->start, std::max<int64_t>(shown->length + dt, 1), shownPitch(*shown));
			}
			else
			{
				const int64_t moved = std::min(dt, shown->length - 1);
				place(*element, shown->start + moved, shown->length - moved,
					landed(*shown, shown->start + moved, shown->pitch));
			}
		}
		if (m_copy)
			placeLine();
	}

	bool KeyEditor::dragged(const Rml::Event& event) const
	{
		const Rml::Context* context = m_root.get()->GetContext();
		const float threshold =
			g_dragThreshold * (context != nullptr ? context->GetDensityIndependentPixelRatio() : 1.0F);
		return std::abs(event.GetParameter("mouse_x", 0.0F) - m_pressedX) >= threshold ||
			std::abs(event.GetParameter("mouse_y", 0.0F) - m_pressedY) >= threshold;
	}

	std::pair<Rml::Vector2f, Rml::Vector2f> KeyEditor::shownArea() const
	{
		// The grid holds all rows inside the vertically scrolled body, and an in-place editor's notes outside the
		// project window's range lie left or right of the grid: what is shown is the grid within the body's client
		// area.
		Rml::Element* grid = m_root.get()->QuerySelector(".key-editor-grid");
		Rml::Element* body = m_root.get()->QuerySelector(".key-editor-body");
		if (grid == nullptr || body == nullptr)
			return {};
		const Rml::Vector2f corner = grid->GetAbsoluteOffset(Rml::BoxArea::Border);
		const Rml::Vector2f end = corner + grid->GetBox().GetSize(Rml::BoxArea::Border);
		const Rml::Vector2f client = body->GetAbsoluteOffset(Rml::BoxArea::Padding);
		const Rml::Vector2f from(std::max(corner.x, client.x), std::max(corner.y, client.y));
		const Rml::Vector2f to(std::max(from.x, std::min(end.x, client.x + body->GetClientWidth())),
			std::max(from.y, std::min(end.y, client.y + body->GetClientHeight())));
		return {from, to};
	}

	void KeyEditor::dragRectangle(const Rml::Event& event)
	{
		Rml::Element* grid = m_root.get()->QuerySelector(".key-editor-grid");
		Rml::Element* rectangle = grid != nullptr ? grid->QuerySelector(".tool-rectangle") : nullptr;
		if (rectangle == nullptr)
			return;
		const Rml::Context* context = grid->GetContext();
		const float ratio = context != nullptr ? context->GetDensityIndependentPixelRatio() : 1.0F;
		const Rml::Vector2f origin = grid->GetAbsoluteOffset(Rml::BoxArea::Border);
		const std::pair<Rml::Vector2f, Rml::Vector2f> area = shownArea();
		// In dp from the grid's corner, within the part of it the note display shows.
		const auto x = [&](float mouse) { return (std::clamp(mouse, area.first.x, area.second.x) - origin.x) / ratio; };
		const auto y = [&](float mouse) { return (std::clamp(mouse, area.first.y, area.second.y) - origin.y) / ratio; };
		const float x0 = x(m_pressedX);
		const float x1 = x(event.GetParameter("mouse_x", 0.0F));
		const float y0 = y(m_pressedY);
		const float y1 = y(event.GetParameter("mouse_y", 0.0F));
		rectangle->SetClass("shown", true);
		rectangle->SetProperty(Rml::PropertyId::Left, Rml::Property(std::min(x0, x1), Rml::Unit::DP));
		rectangle->SetProperty(Rml::PropertyId::Top, Rml::Property(std::min(y0, y1), Rml::Unit::DP));
		rectangle->SetProperty(Rml::PropertyId::Width, Rml::Property(std::abs(x1 - x0), Rml::Unit::DP));
		rectangle->SetProperty(Rml::PropertyId::Height, Rml::Property(std::abs(y1 - y0), Rml::Unit::DP));
	}

	void KeyEditor::selectRectangle(const Rml::Event& event)
	{
		if (Rml::Element* rectangle = m_root.get()->QuerySelector(".key-editor-grid .tool-rectangle"))
			rectangle->SetClass("shown", false);
		const Rml::Element* notes = m_root.get()->QuerySelector(".key-editor-notes");
		if (notes == nullptr || !dragged(event)) // a click: the press has deselected
			return;
		// The rectangle as dragRectangle shows it: it selects no note the note display doesn't show.
		const auto [from, to] = shownArea();
		const float pressedX = std::clamp(m_pressedX, from.x, to.x);
		const float pressedY = std::clamp(m_pressedY, from.y, to.y);
		const float mouseX = std::clamp(event.GetParameter("mouse_x", 0.0F), from.x, to.x);
		const float mouseY = std::clamp(event.GetParameter("mouse_y", 0.0F), from.y, to.y);
		const float x0 = std::min(pressedX, mouseX);
		const float x1 = std::max(pressedX, mouseX);
		const float y0 = std::min(pressedY, mouseY);
		const float y1 = std::max(pressedY, mouseY);
		// Shift adds the notes in it to the selection, Ctrl (Cmd) toggles them within it; the mute tool toggles their
		// mute.
		const bool keep = m_pressShift || m_pressCtrl;
		std::vector<std::pair<uint64_t, uint64_t>> selection = keep ? m_selection : decltype(m_selection){};
		std::vector<const Note*> touched;
		for (int i = 0; i < notes->GetNumChildren(); ++i)
		{
			Rml::Element* element = notes->GetChild(i);
			const Note* note = noteOf(element);
			if (note == nullptr || !note->editable)
				continue;
			const Rml::Vector2f corner = element->GetAbsoluteOffset(Rml::BoxArea::Border);
			const Rml::Vector2f size = element->GetBox().GetSize(Rml::BoxArea::Border);
			if (corner.x >= x1 || corner.x + size.x <= x0 || corner.y >= y1 || corner.y + size.y <= y0)
				continue;
			touched.push_back(note);
			const auto found = std::find(selection.begin(), selection.end(), std::make_pair(note->part, note->id));
			if (found == selection.end())
				selection.emplace_back(note->part, note->id);
			else if (m_pressCtrl)
				selection.erase(found);
		}
		if (m_tool == KeyTool::Mute)
			toggleMute(touched);
		else
			select(std::move(selection));
	}

	// The range selection tool's band from the snapped press to the snapped mouse, across the whole note display
	// (pp. 285-289), while the drag goes on.
	void KeyEditor::dragRange(const Rml::Event& event)
	{
		Rml::Element* band =
			m_root.get() != nullptr ? m_root.get()->QuerySelector(".key-editor-grid .key-editor-range") : nullptr;
		if (band == nullptr)
			return;
		const auto [ticks, pitch] = at(event);
		const int64_t from = snap(m_pressedAt.first, m_snapOff);
		const int64_t to = snap(ticks, m_snapOff);
		placeRange(*band, std::min(from, to), std::max(from, to));
	}

	void KeyEditor::endRange(const Rml::Event& event)
	{
		const auto [ticks, pitch] = at(event);
		const int64_t from = snap(m_pressedAt.first, m_snapOff);
		const int64_t to = snap(ticks, m_snapOff);
		const int64_t start = std::min(from, to);
		const int64_t end = std::max(from, to);
		// The range goes to the view, and every note intersecting it becomes the selection (p. 1137): a click defines
		// the range's start, of length zero, and selects the notes at it.
		setRange(std::make_pair(start, end));
		std::vector<std::pair<uint64_t, uint64_t>> notes;
		for (const Note& note : m_notes)
			if (note.editable && note.start < end && note.start + note.length > start)
				notes.emplace_back(note.part, note.id);
		select(std::move(notes));
	}

	void KeyEditor::placeRange(Rml::Element& band, int64_t start, int64_t end)
	{
		band.SetClass("shown", true);
		const double left = fraction(start);
		band.SetProperty(Rml::PropertyId::Left, percent(left * 100.0));
		band.SetProperty(Rml::PropertyId::Width, percent((fraction(end) - left) * 100.0));
	}

	void KeyEditor::placeRange()
	{
		Rml::Element* band =
			m_root.get() != nullptr ? m_root.get()->QuerySelector(".key-editor-grid .key-editor-range") : nullptr;
		if (band == nullptr)
			return;
		if (m_selectionRange)
			placeRange(*band, m_selectionRange->first, m_selectionRange->second);
		else
			band->SetClass("shown", false);
	}

	// The time warp tool's release (pp. 1193, 1465-1466): the musical position the press snapped to plays at the time
	// under the mouse, as tempo.warp makes it, in one undo step.
	void KeyEditor::endTimeWarp(const Rml::Event& event)
	{
		if (!dragged(event))
			return; // a click warps nothing
		const auto [ticks, pitch] = at(event);
		const TimeContext time = projectTime(m_project, m_userFramesPerSecond);
		edit(m_strings.text("undo.timeWarp"),
			Json::array({{{"command", "tempo.warp"},
				{"parameters",
					{{"position", m_warpFrom}, {"to", time.tempo.toSamples(std::llround(ticks), time.sampleRate)},
						{"follow", false}}}}}));
	}

	void KeyEditor::setNotesMute(const std::vector<const Note*>& notes, const std::function<bool(const Note&)>& muteFor)
	{
		std::map<uint64_t, Json> changes;
		for (const Note* note : notes)
		{
			Json change = noteChange(note->id);
			change["mute"] = muteFor(*note);
			changes[note->part].push_back(std::move(change));
		}
		Json commands = Json::array();
		for (auto& [part, each] : changes)
			commands.push_back({{"command", "note.set"}, {"parameters", {{"part", part}, {"notes", std::move(each)}}}});
		edit(m_strings.text("undo.changeNotes"), std::move(commands)); // the name of note.set's step (#2014)
	}

	void KeyEditor::toggleMute(const std::vector<const Note*>& notes)
	{
		setNotesMute(notes, [](const Note& note) { return !note.mute; });
	}

	// Edit > Mute and Unmute (edit.mute and edit.unmute, reference manual pp. 1139, 1243): the selected notes of every
	// part, in one undo step named as note.set's. Nothing is selected, no note is changed.
	void KeyEditor::setMute(bool mute)
	{
		setNotesMute(selectedNotes(), [mute](const Note&) { return mute; });
	}

	void KeyEditor::placeTrimLine(const Rml::Event& event)
	{
		Rml::Element* grid = m_root.get()->QuerySelector(".key-editor-grid");
		Rml::Element* line = grid != nullptr ? grid->QuerySelector(".key-editor-trim-line") : nullptr;
		if (line == nullptr)
			return;
		const Rml::Context* context = grid->GetContext();
		const float ratio = context != nullptr ? context->GetDensityIndependentPixelRatio() : 1.0F;
		const Rml::Vector2f origin = grid->GetAbsoluteOffset(Rml::BoxArea::Border);
		const bool vertical = event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0;
		const float dx = vertical ? 0.0F : (event.GetParameter("mouse_x", 0.0F) - m_pressedX) / ratio;
		const float dy = (event.GetParameter("mouse_y", 0.0F) - m_pressedY) / ratio;
		// A line from the press, as long as the drag, turned towards the mouse.
		line->SetClass("shown", true);
		line->SetProperty(Rml::PropertyId::Left, Rml::Property((m_pressedX - origin.x) / ratio, Rml::Unit::DP));
		line->SetProperty(Rml::PropertyId::Top, Rml::Property((m_pressedY - origin.y) / ratio, Rml::Unit::DP));
		line->SetProperty(Rml::PropertyId::Width, Rml::Property(std::hypot(dx, dy), Rml::Unit::DP));
		line->SetProperty("transform", "rotate(" + std::to_string(std::atan2(dy, dx)) + "rad)");
	}

	void KeyEditor::trim(const Rml::Event& event)
	{
		Rml::Element* grid = m_root.get()->QuerySelector(".key-editor-grid");
		if (Rml::Element* line = grid != nullptr ? grid->QuerySelector(".key-editor-trim-line") : nullptr)
			line->SetClass("shown", false);
		if (grid == nullptr)
			return;
		// Cuts off the end from the time on, with Alt the start up to it (p. 1215).
		const bool alt = event.GetParameter("alt_key", 0) != 0;
		std::map<uint64_t, Json> changes;
		const auto cut = [&](const Note& note, int64_t at)
		{
			if (!note.editable || at <= note.start || at >= note.start + note.length)
				return;
			Json change = noteChange(note.id);
			change["length"] = alt ? note.start + note.length - at : at - note.start;
			for (const Part& part : m_parts)
				if (alt && part.id == note.part)
					change["position"] = at - part.start;
			changes[note.part].push_back(change);
		};
		if (!dragged(event))
		{
			if (m_pressed)
				cut(*m_pressed, std::llround(m_pressedAt.first));
		}
		else
		{
			// The line from the press to the release, with Ctrl (Cmd) straight up or down from the press, crosses each
			// row it spans at the time where it passes the row's middle; within a single row, at the release.
			const Rml::Vector2f origin = grid->GetAbsoluteOffset(Rml::BoxArea::Border);
			const float high = std::max(grid->GetBox().GetSize(Rml::BoxArea::Border).y, 1.0F);
			const auto rows = static_cast<float>(m_order.size());
			const float from = (m_pressedY - origin.y) / high * rows;
			const float to = (event.GetParameter("mouse_y", 0.0F) - origin.y) / high * rows;
			const bool vertical = event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0;
			const float endX = vertical ? m_pressedX : event.GetParameter("mouse_x", 0.0F);
			const auto first = static_cast<int>(std::floor(std::min(from, to)));
			const auto last = static_cast<int>(std::floor(std::max(from, to)));
			for (const Note& note : m_notes)
			{
				const int row = m_rowOf.at(static_cast<size_t>(shownPitch(note)));
				if (row < first || row > last)
					continue;
				const float along = first == last
					? 1.0F
					: std::clamp((static_cast<float>(row) + 0.5F - from) / (to - from), 0.0F, 1.0F);
				cut(note, std::llround(at(m_pressedX + (along * (endX - m_pressedX)), m_pressedY).first));
			}
		}
		Json commands = Json::array();
		for (auto& [part, items] : changes)
			commands.push_back({{"command", "note.set"}, {"parameters", {{"part", part}, {"notes", items}}}});
		edit(m_strings.text("undo.changeNotes"), std::move(commands));
	}

	void KeyEditor::sound(std::optional<int> pitch, int velocity)
	{
		// Into the track's channel as if from its MIDI input (midi.inject), on MIDI channel 1 as chord.audition plays;
		// without an audio device or an instrument nothing sounds, which is no error to report. The drum editor plays
		// the sound of the pitch itself, not the first with its I-note (drumSounds).
		if (const auto sounding = std::exchange(m_sounding, std::nullopt))
			injectNote(m_binding, sounding->first, sounding->second, 0, m_drum);
		if (!pitch)
			return;
		const Json activeTrack = m_view.value("activeTrack", Json(0));
		for (const Json& track : m_project.value("tracks", Json::array()))
			if (track.at("id") == activeTrack && track.value("channel", Json()).is_number_unsigned())
			{
				m_sounding = std::make_pair(track.at("channel").get<uint64_t>(), *pitch);
				injectNote(m_binding, m_sounding->first, *pitch, velocity, m_drum);
			}
	}

	void KeyEditor::endDraw(const NoteDraw& draw)
	{
		m_gesture = Gesture::None;
		removeDrawn();
		if (Rml::Element* velocity = m_root.get()->QuerySelector(".key-editor-velocity"))
			velocity->SetClass("off", true);
		// The drumstick repeats notes at every line of the grid it was dragged over (p. 1241), with Snap off at every
		// step from where it was pressed.
		const int64_t step = grid(draw.pitch);
		const Part* part = partAt(draw.start);
		std::vector<std::pair<int64_t, int>> notes;
		if (part == nullptr)
			return;
		int64_t start = draw.start;
		do
		{
			notes.emplace_back(start, draw.pitch);
			start = m_snapOff ? start + step : nextGridLine(m_time.signatures, start, step);
		} while (start < std::min(draw.repeatTo, part->end));
		addNotes(*part, notes, draw.length, draw.velocity);
	}

	void KeyEditor::endExpression()
	{
		// Every selected note the gesture reached gets the points it drew in the range it swept, in one undo step. Only
		// those go to the engine, not the note's whole list from this copy of the project: the copy can be a read
		// older than the last edit, made before that edit's read arrived, and would send that edit's points back
		// (#1795). While the copy may lack the last edit, a note the gesture reached goes also when the copy has no
		// change there, as that edit may have drawn a point there; else such an edit changes nothing and stays here,
		// so that it doesn't count as a change of the project, which a history.transaction of several parts would.
		m_gesture = Gesture::None;
		const std::string type = m_view.value("expressionType", std::string("tuning"));
		const bool behind = expressionBehind();
		const bool oneShot = oneShotActive() && m_tool == KeyTool::Draw;
		std::map<uint64_t, Json> changes;
		for (const Note* note : expressionNotes())
		{
			if (oneShot)
			{
				const Json oneShotPoints = drawn(*note);
				if (oneShotPoints.empty())
					continue;
				Json change = noteChange(note->id);
				int64_t last = 0;
				for (const Json& point : note->expressions)
					if (point.at("type") == type)
						last = std::max(last, point.at("position").get<int64_t>());
				change["from"] = 0;
				change["to"] = last;
				change["points"] = oneShotPoints;
				changes[note->part].push_back(change);
				continue;
			}
			if ((behind && m_paintFrom < note->start + note->length && m_paintTo >= note->start) ||
				edited(*note) != note->expressions)
			{
				Json change = noteChange(note->id);
				change["from"] = m_paintFrom - note->start;
				change["to"] = m_paintTo - note->start;
				change["points"] = drawn(*note);
				changes[note->part].push_back(change);
			}
		}
		m_painted.clear();
		renderExpression(); // the notes as they are, until the engine's change shows the edit
		Json commands = Json::array();
		for (auto& [part, items] : changes)
			commands.push_back({{"command", "note.replaceExpression"},
				{"parameters", {{"part", part}, {"type", type}, {"notes", items}}}});
		// The engine's name for the step, so that the same gesture gets the same name whether it changes one part (a
		// lone note.replaceExpression) or several (a history.transaction).
		sendExpressionEdit(m_strings.text("undo.changeNoteExpression"), std::move(commands));
	}

	void KeyEditor::sendExpressionEdit(const std::string& description, Json commands)
	{
		if (commands.empty())
			return;
		++m_expressionEdits;
		edit(description, std::move(commands),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired())
					return;
				// The answers come in order. One that changed nothing brings no history.changed, so no read after it,
				// and the project shown lacks nothing of it: it doesn't keep the editor behind (#1831).
				++m_expressionAnswered;
				if (changedExpression(result))
					m_expressionChanged = m_binding.handed();
			});
	}

	void KeyEditor::release(Rml::Event& event)
	{
		const Gesture gesture = std::exchange(m_gesture, Gesture::None);
		if (gesture == Gesture::None)
			return;
		// The keyboard's and scrollbar's drags edit nothing; the note an earlier press remembered must not resize
		// either.
		if (gesture == Gesture::ZoomScroll || gesture == Gesture::HorizontalScroll)
		{
			m_pressed.reset();
			return;
		}
		if (gesture == Gesture::Expression)
		{
			m_gesture = Gesture::Expression;
			paint(event);
			endExpression();
			return;
		}
		if (gesture == Gesture::ExpressionSelect)
		{
			expressionSelectRect(event);
			return;
		}
		if (gesture == Gesture::ExpressionMove || gesture == Gesture::ExpressionSmart)
		{
			m_gesture = gesture;
			endExpressionSelection(event);
			return;
		}
		if (gesture == Gesture::SoundOrder)
		{
			// The sound takes the place of the row it is dropped on, the others move up or down by one.
			const Rml::Context* context = m_root.get()->GetContext();
			const float ratio = context != nullptr ? context->GetDensityIndependentPixelRatio() : 1.0F;
			const float y = event.GetParameter("mouse_y", 0.0F);
			const int to = soundRowAt(y, false);
			const Json* map = activeMap();
			const auto from = std::find(m_order.begin(), m_order.end(), m_orderPitch);
			if (map != nullptr && from != m_order.end() && std::abs(y - m_pressedY) >= g_dragThreshold * ratio &&
				to != static_cast<int>(from - m_order.begin()))
			{
				std::vector<int> order = m_order;
				order.erase(order.begin() + (from - m_order.begin()));
				order.insert(order.begin() + to, m_orderPitch);
				m_binding.send("drumMap.set", {{"map", map->at("id")}, {"order", order}});
			}
			return;
		}
		const auto [ticks, pitch] = at(event);
		if (gesture == Gesture::Erase && m_pressed)
		{
			// The drumstick deletes the note clicked, and with a drag to the right the notes of its sound up to
			// where it is released (p. 1242). A click that hardly moves deletes only that note, not the doubles and
			// close flams under the mouse.
			const Rml::Context* context = m_root.get()->GetContext();
			const float ratio = context != nullptr ? context->GetDensityIndependentPixelRatio() : 1.0F;
			const bool dragged = event.GetParameter("mouse_x", 0.0F) - m_pressedX >= g_dragThreshold * ratio;
			std::map<uint64_t, Json> removed;
			const int64_t until = std::max(static_cast<int64_t>(std::llround(ticks)), m_pressed->start);
			for (const Note& each : m_notes)
				if (each.editable && each.pitch == m_pressed->pitch &&
					(each.id == m_pressed->id || (dragged && each.start >= m_pressed->start && each.start <= until)))
					removed[each.part].push_back(each.id);
			Json commands = Json::array();
			for (const auto& [part, notes] : removed)
				commands.push_back({{"command", "note.remove"}, {"parameters", {{"part", part}, {"notes", notes}}}});
			edit(m_strings.text("undo.removeNotes"), std::move(commands));
			return;
		}
		if (gesture == Gesture::Draw)
		{
			endDraw(noteDraw(event));
			return;
		}
		if (gesture == Gesture::Select)
		{
			selectRectangle(event);
			return;
		}
		if (gesture == Gesture::Range)
		{
			endRange(event);
			return;
		}
		if (gesture == Gesture::TimeWarp)
		{
			endTimeWarp(event);
			return;
		}
		if (gesture == Gesture::Trim)
		{
			trim(event);
			return;
		}
		if (gesture == Gesture::Line)
		{
			m_gesture = Gesture::Line;
			followLine(event);
			endLine();
			return;
		}
		if (!m_pressed)
			return;
		// A move or resize of the selected notes, the pressed one snapped (pp. 1213-1214).
		const bool end = gesture == Gesture::ResizeEnd;
		const int rows = gesture == Gesture::Move
			? m_rowOf.at(static_cast<size_t>(pitch)) - m_rowOf.at(static_cast<size_t>(m_pressedAt.second))
			: 0;
		const int64_t dt = delta(gesture, ticks, rows);
		if (m_copy)
			placeLine(); // the dragged copies go
		if (dt == 0 && rows == 0)
			return;
		if (m_copy)
		{
			if (dragged(event)) // a click only selects, also a note off the grid
				copyDragged(dt, rows);
			return;
		}
		if (stretching(gesture))
		{
			stretch(end, dt);
			return;
		}
		std::map<uint64_t, Json> changes;
		for (const Note* note : selectedNotes())
		{
			const int64_t from = partStart(note->part);
			Json change = noteChange(note->id);
			if (gesture == Gesture::Move)
			{
				if (note->start + dt < from || shifted(note->pitch, rows) < 0)
					return; // nothing moves before its part or out of the pitches
				change["position"] = note->start + dt - from;
				change["pitch"] = shifted(note->pitch, rows);
			}
			else if (end)
			{
				change["length"] = std::max<int64_t>(note->length + dt, 1);
			}
			else
			{
				const int64_t moved = std::max(std::min(dt, note->length - 1), from - note->start);
				change["position"] = note->start + moved - from;
				change["length"] = note->length - moved;
			}
			changes[note->part].push_back(change);
		}
		Json commands = Json::array();
		for (auto& [part, items] : changes)
			commands.push_back({{"command", "note.set"}, {"parameters", {{"part", part}, {"notes", items}}}});
		// Selected controller events move with the notes (p. 1188), such as those Auto Select Controllers selects.
		std::map<uint64_t, Json> controllers;
		for (const Json& selected : m_view.value("controllerSelection", Json::array()))
			for (const Json& part : gesture == Gesture::Move ? m_project.at("midiParts") : Json::array())
				if (part.at("id") == selected.at("part"))
					for (const Json& controller : part.at("controllers"))
						if (controller.at("id") == selected.at("controller"))
							controllers[part.at("id").get<uint64_t>()].push_back({{"id", controller.at("id")},
								{"position", std::max<int64_t>(controller.at("position").get<int64_t>() + dt, 0)}});
		for (auto& [part, items] : controllers)
			commands.push_back(
				{{"command", "controller.set"}, {"parameters", {{"part", part}, {"controllers", items}}}});
		edit(m_strings.text("undo.changeNotes"), std::move(commands));
	}

	engine::midi::StretchSpan KeyEditor::timeStretch(bool end, int64_t dt) const
	{
		// The selection's span, in project ticks, and the span it gets: the resized edge moves by dt, bent by the
		// Stretch Curve setting.
		const std::vector<const Note*> notes = selectedNotes();
		if (notes.empty())
			return {};
		engine::midi::StretchSpan span{
			std::numeric_limits<int64_t>::max(), std::numeric_limits<int64_t>::min(), 0, 0, m_stretchCurve};
		for (const Note* note : notes)
		{
			span.from = std::min(span.from, note->start);
			span.to = std::max(span.to, note->start + note->length);
		}
		span.newFrom = end ? span.from : std::min(span.from + dt, span.to - 1);
		span.newTo = end ? std::max(span.to + dt, span.from + 1) : span.to;
		for (const Note* note : notes)
			for (const Part& part : m_parts)
				if (part.id == note->part && span.at(note->start) < part.start)
					return {}; // nothing moves before its part
		return span;
	}

	bool KeyEditor::stretching(Gesture gesture) const
	{
		// Only the object selection tool's resizes: the drumstick resizes with Show Note Length too (p. 1242).
		return m_stretch && m_tool == KeyTool::ObjectSelection &&
			(gesture == Gesture::ResizeStart || gesture == Gesture::ResizeEnd);
	}

	void KeyEditor::stretch(bool end, int64_t dt)
	{
		const engine::midi::StretchSpan span = timeStretch(end, dt);
		if (span.unchanged())
			return;
		// midi.stretch scales the notes, their expression points and the selected controller events in the span
		// together (p. 266), the notes of every part in one undo step.
		std::set<uint64_t> parts;
		Json notes = Json::array();
		for (const Note* note : selectedNotes())
		{
			parts.insert(note->part);
			notes.push_back(note->id);
		}
		Json controllers = Json::array();
		for (const Json& selected : m_view.value("controllerSelection", Json::array()))
		{
			parts.insert(selected.at("part").get<uint64_t>());
			controllers.push_back(selected.at("controller"));
		}
		m_binding.send("midi.stretch",
			{{"parts", parts}, {"notes", std::move(notes)}, {"controllers", std::move(controllers)},
				{"length", span.newTo - span.newFrom}, {"anchor", end ? "start" : "end"}, {"curve", span.curve}});
	}

	void KeyEditor::releaseOutside(Rml::Event& event)
	{
		Rml::Context* context = m_root.get()->GetContext();
		const auto [grid, track] = foreignInPlaceGrid(context != nullptr ? context->GetHoverElement() : nullptr);
		switch (m_gesture)
		{
		case Gesture::Move:
			// Over another in-place editor's grid a move drops the selected notes there (p. 1261).
			if (grid != nullptr)
			{
				m_gesture = Gesture::None;
				moveToInPlace(event, *grid, track);
				return;
			}
			cancelGesture();
			return;
		case Gesture::ResizeStart:
		case Gesture::ResizeEnd:
			cancelGesture();
			return;
		default:
			release(event);
			return;
		}
	}

	void KeyEditor::cancelGesture()
	{
		const Gesture ended = std::exchange(m_gesture, Gesture::None);
		if (ended == Gesture::None)
			return;
		if (ended == Gesture::SoundOrder)
			soundRowAt(0.0F, false); // no row is the drop target any more
		removeDrawn();
		if (Rml::Element* velocity = m_root.get()->QuerySelector(".key-editor-velocity"))
			velocity->SetClass("off", true);
		for (const char* shown :
			{".key-editor-grid .tool-rectangle", ".key-editor-grid .key-editor-range", ".key-editor-trim-line"})
			if (Rml::Element* element = m_root.get()->QuerySelector(shown))
				element->SetClass("shown", false);
		if (Rml::Element* rectangle = m_root.get()->QuerySelector(".key-expression-area .tool-rectangle"))
			rectangle->SetClass("shown", false);
		m_expressionSmart = ExpressionSmart::None;
		m_draggedTo.reset();
		m_pressed.reset();
		placeItems();
		dragDuringGesture();
	}

	void KeyEditor::dragDuringGesture()
	{
		Rml::Element* root = m_root.get();
		const bool on = m_gesture != Gesture::None;
		// The keyboard's zoom strip is a drag element wherever the keyboard sits: beside the grid, or in the track
		// list's row (setKeysHost).
		if (Rml::Element* keys = m_keys.get())
			setClass(keys, "in-gesture", on);
		if (root == nullptr || root->IsClassSet("in-gesture") == on)
			return;
		root->SetClass("in-gesture", on);
		// RmlUi looks for the drag element right after the press's mousedown and double click, from the computed
		// values: the press that starts a gesture needs them with the class, the press that ends a lost one, or
		// comes in the same frame as a release, without it, as the list editor's body does (#1756).
		if (Rml::ElementDocument* owner = root->GetOwnerDocument())
			owner->UpdateDocument();
	}

	std::pair<Rml::Element*, uint64_t> KeyEditor::foreignInPlaceGrid(Rml::Element* hovered) const
	{
		// Only an in-place editor drops its notes into another one (p. 1261): the other editors' grids lie on time
		// axes of their own, so a drop there wouldn't land at the time under the mouse.
		if (m_name.rfind("inPlace:", 0) != 0)
			return {nullptr, 0};
		Rml::Element* grid = nullptr;
		for (Rml::Element* up = hovered; up != nullptr; up = up->GetParentNode())
		{
			if (up->IsClassSet("key-editor-grid"))
			{
				grid = up;
			}
			else if (up->IsClassSet("in-place-editor"))
			{
				const auto track = up->GetAttribute<Rml::String>("track", "");
				if (grid != nullptr && !track.empty() && "inPlace:" + track != m_name)
					return {grid, std::stoull(track)};
				return {nullptr, 0};
			}
		}
		return {nullptr, 0};
	}

	// A move released over another in-place editor's grid (p. 1261): the selected notes go to the target track's
	// part at the drop's time, as note.move, which keeps their distances to the pressed one and everything they
	// have; one note.move per source part, in one history.transaction when there are several, so one undo step
	// brings them all back.
	void KeyEditor::moveToInPlace(const Rml::Event& event, Rml::Element& grid, uint64_t track)
	{
		placeLine(); // the copies that a drag with Alt showed go
		const std::vector<const Note*> notes = selectedNotes();
		if (notes.empty() || !m_pressed)
		{
			m_pressed.reset();
			return;
		}
		// The drop in the target's grid: its x lies on the same timeline as this one's, its row gives the pitch.
		const Rml::Vector2f origin = grid.GetAbsoluteOffset(Rml::BoxArea::Border);
		const Rml::Vector2f size = grid.GetBox().GetSize(Rml::BoxArea::Border);
		if (size.x <= 0.0F || size.y <= 0.0F)
		{
			placeItems(); // the dragged notes back where they are
			return;
		}
		const double x = (event.GetParameter("mouse_x", 0.0F) - origin.x) / size.x;
		const double y = (event.GetParameter("mouse_y", 0.0F) - origin.y) / size.y;
		const double ticks = axisTicks(x, m_from, m_to, m_tempo);
		const int row = std::clamp(static_cast<int>(std::floor(y * g_pitches)), 0, g_pitches - 1);
		const int64_t dt = delta(Gesture::Move, ticks);
		const int rows = row - m_rowOf.at(static_cast<size_t>(m_pressedAt.second));
		// The target track's part where the pressed note lands, on the project's timeline.
		const TimeContext time = projectTime(m_project, m_userFramesPerSecond);
		std::map<uint64_t, const Json*> tracks;
		const auto trackList = m_project.find("tracks");
		if (trackList != m_project.end())
			for (const Json& each : *trackList)
				tracks[each.at("id").get<uint64_t>()] = &each;
		const int64_t pressedStart = m_pressed->start + dt;
		const Json* target = nullptr;
		int64_t targetStart = 0;
		const auto parts = m_project.find("midiParts");
		const auto trackJson = tracks.find(track);
		if (parts != m_project.end() && trackJson != tracks.end())
			for (const Json& part : *parts)
			{
				if (part.at("track").get<uint64_t>() != track)
					continue;
				const auto position = part.at("position").get<int64_t>();
				const int64_t start = ticksOf(*trackJson->second, position, time);
				const int64_t end = ticksOf(*trackJson->second, position + part.at("length").get<int64_t>(), time);
				if (pressedStart >= start && pressedStart < end)
				{
					target = &part;
					targetStart = start;
					break;
				}
			}
		if (target == nullptr)
		{
			placeItems(); // no part to take the notes: they stay where they are
			return;
		}
		// Every note has to fit the pitches and start in the target part or later, as for a move within one.
		for (const Note* note : notes)
			if (note->start + dt < targetStart || shifted(note->pitch, rows) < 0)
			{
				placeItems();
				return;
			}
		// The selected notes and controller events by their part: each part's go as one note.move, which keeps
		// everything they have; the controller events go along as in a move within the editor (p. 1188). Several
		// parts go in one history.transaction, so the move is one undo step either way.
		const int semitones = m_order.at(static_cast<size_t>(row)) - m_pressedAt.second;
		if (m_copy)
		{
			m_pressed.reset();
			sendCopies(m_binding, "inPlace:" + std::to_string(track), m_strings.text("undo.addNotes"),
				copiesOf(m_project, selectedEvents(),
					[this, dt, semitones, targetStart, to = target->at("id").get<uint64_t>()](
						uint64_t& part, Json& event)
					{
						event["position"] = std::max<int64_t>(
							event.at("position").get<int64_t>() + partStart(part) + dt - targetStart, 0);
						if (const auto pitch = event.find("pitch"); pitch != event.end())
							*pitch = pitch->get<int>() + semitones;
						part = to;
					}));
			return;
		}
		std::map<uint64_t, std::pair<Json, Json>> moving;
		const auto of = [&moving](uint64_t part) -> std::pair<Json, Json>&
		{ return moving.try_emplace(part, Json::array(), Json::array()).first->second; };
		for (const Note* note : notes)
			of(note->part).first.push_back(note->id);
		for (const Json& selected : m_view.value("controllerSelection", Json::array()))
			of(selected.at("part").get<uint64_t>()).second.push_back(selected.at("controller"));
		Json commands = Json::array();
		for (const auto& [part, ids] : moving)
			commands.push_back({{"command", "note.move"},
				{"parameters",
					{{"part", part}, {"notes", ids.first}, {"controllers", ids.second}, {"target", target->at("id")},
						{"ticks", dt}, {"semitones", semitones}}}});
		m_pressed.reset();
		edit(m_strings.text("undo.moveNotes"), std::move(commands));
	}

	// With the object selection tool a double click on a note deletes it, in the empty grid it inserts a note of the
	// length quantize's length (p. 1211). In the drum editor a drag to the right after it, as with the drumstick,
	// inserts a note at every step of the grid, or with Snap on deletes the sound's notes up to the release
	// (pp. 1241-1242).
	void KeyEditor::doubleClick(Rml::Event& event)
	{
		if (m_tool != KeyTool::ObjectSelection || m_expressionOpen)
			return;
		Rml::Element* root = m_root.get();
		const Rml::Element* area = root->QuerySelector(".key-editor-grid");
		bool inGrid = false;
		for (const Rml::Element* each = event.GetTargetElement(); each != nullptr && each != root;
			each = each->GetParentNode())
			inGrid = inGrid || each == area;
		if (!inGrid)
			return;
		m_gesture = Gesture::None;
		const bool off = snapOff(event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0);
		if (const Note* pressed = noteOf(event.GetTargetElement()); pressed != nullptr)
		{
			// With Double-Click Opens Note Expression Editor it opens the expression editor on the note, or on the
			// selected notes if it is one of them (p. 1308).
			if (pressed->editable && !m_drum && m_view.value("expressionDoubleClick", false))
			{
				if (!selected(*pressed))
					select({{pressed->part, pressed->id}});
				m_expressionTarget.clear();
				m_expressionNote = {pressed->part, pressed->id}; // the editor centers on it
				m_expressionOpen = true;
				renderExpression();
				return;
			}
			if (pressed->editable && m_drum && !off)
			{
				m_pressed = *pressed; // the release deletes it, as the drumstick's does
				m_gesture = Gesture::Erase;
			}
			else if (pressed->editable)
			{
				edit(m_strings.text("undo.removeNotes"),
					Json::array({{{"command", "note.remove"},
						{"parameters", {{"part", pressed->part}, {"notes", Json::array({pressed->id})}}}}}));
			}
			return;
		}
		const auto [ticks, pitch] = at(event);
		if (m_drum)
		{
			m_pressedAt.second = pitch;
			m_pressedY = event.GetParameter("mouse_y", 0.0F);
			m_snapOff = off;
			startDraw(ticks); // the release inserts, as the drumstick's does
			return;
		}
		const int64_t start = off ? std::llround(ticks) : gridLineBefore(m_time.signatures, ticks, grid());
		if (const Part* part = partAt(start))
			addNotes(*part, {{start, pitch}}, lengthQuantize(pitch));
	}

	const Json* KeyEditor::articulationMap(const Note& note) const
	{
		for (const Part& part : m_parts)
			if (part.id == note.part)
				return trackArticulationMap(m_project, part.track);
		return nullptr;
	}

	void KeyEditor::chooseAttribute(const std::string& name)
	{
		toggleAttributeOn(selectedNotes(), name);
	}

	void KeyEditor::toggleAttributeOn(const std::vector<const Note*>& notes, const std::string& name)
	{
		const Json* map = notes.empty() ? nullptr : articulationMap(*notes.front());
		if (map == nullptr)
			return;
		const auto& first = notes.front()->articulations;
		const bool remove = std::find(first.begin(), first.end(), name) != first.end();
		std::map<uint64_t, Json> changes;
		for (const Note* note : notes)
		{
			if (articulationMap(*note) != map)
				continue; // a note of a track with another map, or none
			const bool has =
				std::find(note->articulations.begin(), note->articulations.end(), name) != note->articulations.end();
			if (has != remove)
				continue; // it already has the attribute, or hasn't when it goes
			Json change = noteChange(note->id);
			change["articulations"] = toggleAttribute(*map, note->articulations, name);
			changes[note->part].push_back(change);
		}
		Json commands = Json::array();
		for (auto& [part, items] : changes)
			commands.push_back({{"command", "note.set"}, {"parameters", {{"part", part}, {"notes", items}}}});
		edit(m_strings.text("undo.changeNotes"), std::move(commands));
	}

	const Json* KeyEditor::activeMap() const
	{
		const Json activeTrack = m_view.value("activeTrack", Json(0));
		uint64_t id = 0;
		for (const Json& track : m_project.value("tracks", Json::array()))
			if (track.at("id") == activeTrack)
				id = track.value("drumMap", uint64_t{0});
		if (id != 0 && m_project.contains("drumMaps"))
			for (const Json& map : m_project.at("drumMaps"))
				if (map.at("id") == id)
					return &map;
		return nullptr;
	}

	Json KeyEditor::activeTrack() const
	{
		const Json id = m_view.value("activeTrack", Json(0));
		for (const Json& track : m_project.value("tracks", Json::array()))
			if (track.at("id") == id)
				return track;
		return Json::object();
	}

	std::vector<std::string> KeyEditor::soundNames() const
	{
		const auto names = m_view.find("soundNames");
		return names != m_view.end() && names->is_array() ? names->get<std::vector<std::string>>()
														  : std::vector<std::string>(static_cast<size_t>(g_pitches));
	}

	// The key editor's rows go from the highest pitch down; the drum editor's follow the drum map's order, or without
	// one go up from pitch 0.
	void KeyEditor::updateOrder()
	{
		m_order.clear();
		if (const Json* map = m_drum ? activeMap() : nullptr)
			m_order = map->at("order").get<std::vector<int>>();
		if (m_order.size() != static_cast<size_t>(g_pitches))
		{
			m_order.clear();
			for (int pitch = 0; pitch < g_pitches; ++pitch)
				m_order.push_back(m_drum ? pitch : g_pitches - 1 - pitch);
		}
		const bool visibility = m_drum && m_view.value("pitchVisibility", false);
		// Show Drum Sounds with Events (#1493, p. 1234): the sounds that the shown parts have notes of, or all of them
		// while they have none; Show Drum Sounds in Use by Instrument likewise.
		const std::string visibleSounds = visibility ? m_view.value("visibleSounds", std::string("all")) : "all";
		std::vector<bool> used(static_cast<size_t>(g_pitches), false);
		bool filter = false;
		if (visibleSounds == "withEvents")
			for (const Note& note : m_notes)
			{
				used.at(static_cast<size_t>(note.pitch)) = true;
				filter = true;
			}
		// Show Drum Sounds in Use by Instrument: the sounds whose pads the instrument plays, if it can tell.
		if (const auto inUse = m_view.find("soundsInUse");
			visibleSounds == "inUse" && inUse != m_view.end() && inUse->is_array())
			for (const Json& pitch : *inUse)
			{
				used.at(pitch.get<size_t>()) = true;
				filter = true;
			}
		if (filter)
		{
			m_order.erase(std::remove_if(m_order.begin(), m_order.end(),
							  [&used](int pitch) { return !used.at(static_cast<size_t>(pitch)); }),
				m_order.end());
		}
		if (visibility && m_view.value("reverseSounds", false))
			std::reverse(m_order.begin(), m_order.end());
		// A pitch the list doesn't show has no row, and its notes no element (render).
		m_rowOf.assign(static_cast<size_t>(g_pitches), -1);
		for (size_t row = 0; row < m_order.size(); ++row)
			m_rowOf.at(static_cast<size_t>(m_order[row])) = static_cast<int>(row);
	}

	// The drum sound list (pp. 1233-1234): a row per sound in the map's order with its pitch, and with a map its name,
	// mute button, snap, I-note, O-note, channel and output, which a double click edits, the output as a pop-up of
	// the outputs: the instrument tracks and the MIDI output ports (p. 1238); without a map only the pitches.
	std::string KeyEditor::soundsRml() const
	{
		const Json* map = activeMap();
		const std::vector<std::string> names = map != nullptr ? std::vector<std::string>() : soundNames();
		std::string rml;
		const auto field = [this](const char* name, const char* titleId, const std::string& value)
		{
			return std::string(R"(<textdisplay class="drum-sound-field drum-sound-)") + name + R"(" sound-field=")" +
				name + R"(" title=")" + Rml::StringUtilities::EncodeRml(m_strings.text(titleId)) +
				R"(" data-i18n-user="" value=")" + Rml::StringUtilities::EncodeRml(value) + R"("/>)";
		};
		for (const int pitch : m_order)
		{
			rml += R"(<div class="key-editor-key drum-sound" pitch=")" + std::to_string(pitch) +
				R"("><span class="drum-sound-pitch" data-i18n-user="">)" + engine::midi::pitchName(pitch) + "</span>";
			if (map != nullptr)
			{
				const Json& sound = map->at("sounds").at(static_cast<size_t>(pitch));
				const Json& channel = sound.at("channel");
				const std::string channelText =
					channel.is_null() ? m_strings.text("drumMaps.anyChannel") : std::to_string(channel.get<int>() + 1);
				rml += std::string(R"(<button class="drum-sound-mute)") +
					(sound.at("mute").get<bool>() ? " checked" : "") + R"(" title=")" +
					Rml::StringUtilities::EncodeRml(m_strings.text("drumMaps.mute")) + R"(">)" +
					Rml::StringUtilities::EncodeRml(m_strings.text("toolbar.muteShort")) + "</button>" +
					R"(<textdisplay class="drum-sound-name" sound-field="name" title=")" +
					Rml::StringUtilities::EncodeRml(m_strings.text("drumMaps.drumSound")) +
					R"(" data-i18n-user="" value=")" +
					Rml::StringUtilities::EncodeRml(sound.at("name").get<std::string>()) + R"("/>)" +
					field("snap", "drumMaps.snap", sound.at("snap").get<std::string>()) +
					field("iNote", "drumMaps.iNote", engine::midi::pitchName(sound.at("iNote").get<int>())) +
					field("oNote", "drumMaps.oNote", engine::midi::pitchName(sound.at("oNote").get<int>())) +
					field("channel", "drumMaps.channel", channelText) +
					R"(<select class="drum-sound-field drum-sound-output" sound-field="output" title=")" +
					Rml::StringUtilities::EncodeRml(m_strings.text("drumMaps.output")) + R"(" pitch=")" +
					std::to_string(pitch) + R"("></select>)";
			}
			else if (const std::string& name = names.at(static_cast<size_t>(pitch)); !name.empty())
			{
				rml += R"(<span class="drum-sound-name" data-i18n-user="">)" + Rml::StringUtilities::EncodeRml(name) +
					"</span>";
			}
			rml += "</div>";
		}
		return rml;
	}

	void KeyEditor::renderDrumMap()
	{
		Rml::Element* root = m_root.get();
		const Json* map = activeMap();
		// A grid row per sound the list shows (Show Drum Sounds with Events).
		if (Rml::Element* rows = root->QuerySelector(".key-editor-rows");
			rows != nullptr && static_cast<size_t>(rows->GetNumChildren()) != m_order.size())
		{
			std::string rml;
			for (size_t row = 0; row < m_order.size(); ++row)
				rml += R"(<div class="key-editor-row"/>)";
			rows->SetInnerRML(rml);
		}
		if (Rml::Element* keys = root->QuerySelector(".key-editor-keys"))
		{
			if (std::string rml = soundsRml(); rml != m_soundsRml)
			{
				keys->SetInnerRML(rml);
				m_soundsRml = std::move(rml);
			}
			// Each sound's Output as a pop-up of the outputs (p. 1238): Default, the instrument tracks and the MIDI
			// output ports, and one that isn't there now last, as unavailable.
			Rml::ElementList outputs;
			keys->QuerySelectorAll(outputs, "select[sound-field=output]");
			for (Rml::Element* select : outputs)
			{
				const Json& sound = map->at("sounds").at(static_cast<size_t>(std::stoi(attribute(*select, "pitch"))));
				const std::string output = sound.at("output").get<std::string>();
				widgets::fill(*select, soundOutputChoices(m_project, m_ports, output, m_strings), output);
				widgets::markUserOptions(*select);
			}
		}
		if (Rml::Element* button = root->QuerySelector("#drum-map"))
			setInner(button,
				map != nullptr ? R"(<span data-i18n-user="">)" +
						Rml::StringUtilities::EncodeRml(map->at("name").get<std::string>()) + "</span>"
							   : Rml::StringUtilities::EncodeRml(m_strings.text("keyEditor.noDrumMap")));
		// The Map menu (p. 1234): No Drum Map and the project's maps, the track's checked, then the Drum Map Setup's
		// New Map, New Copy and Remove (p. 1236) for the track's map.
		const auto text = [this](const char* id) { return Rml::StringUtilities::EncodeRml(m_strings.text(id)); };
		const Json current = map != nullptr ? map->at("id") : Json(0);
		std::string rml = std::string(R"(<menuitem type="toggle" drum-map="0")") + (current == 0 ? " checked" : "") +
			">" + text("keyEditor.noDrumMap") + "</menuitem>";
		for (const Json& each : m_project.value("drumMaps", Json::array()))
			rml += R"(<menuitem type="toggle" data-i18n-user="" drum-map=")" +
				std::to_string(each.at("id").get<uint64_t>()) + "\"" + (each.at("id") == current ? " checked" : "") +
				">" + Rml::StringUtilities::EncodeRml(each.at("name").get<std::string>()) + "</menuitem>";
		rml += R"(<menuseparator/><menuitem drum-map-action="new">)" + text("drumMaps.newMap") + "</menuitem>";
		if (map != nullptr)
			rml += R"(<menuitem drum-map-action="copy">)" + text("drumMaps.newCopy") + "</menuitem>" +
				R"(<menuitem drum-map-action="remove">)" + text("common.remove") + "</menuitem>";
		// Create Drum Map from Instrument (p. 1238), for an instrument that tells its sounds.
		const auto inUse = m_view.find("soundsInUse");
		rml += std::string(R"(<menuseparator/><menuitem drum-map-action="instrument")") +
			(inUse != m_view.end() && inUse->is_array() ? "" : " disabled") + ">" +
			text("keyEditor.createDrumMapFromInstrument") + "</menuitem>";
		rml += R"(<menuitem drum-map-action="setup">)" + text("menu.midi.drumMapSetup") + "</menuitem>";
		if (Rml::Element* menu = m_drum && m_menus.size() > 3 ? m_menus[3].get() : nullptr;
			menu != nullptr && rml != m_mapMenuRml)
		{
			menu->SetInnerRML(rml);
			m_mapMenuRml = rml;
		}
	}

	// A map chosen in the Map menu becomes the active track's; New Map and New Copy add one that does, in the same undo
	// step, Remove removes the track's; Drum Map Setup opens the setup.
	void KeyEditor::drumMapMenu(Rml::Element& target)
	{
		const Json track = m_view.value("activeTrack", Json(0));
		const std::string action = attribute(target, "drum-map-action");
		if (action == "setup")
		{
			if (m_drumMapSetup)
				m_drumMapSetup();
			return;
		}
		if (track == 0 || target.HasAttribute("disabled"))
			return;
		if (action == "instrument")
		{
			m_binding.send("drumMap.fromInstrument", {{"track", track}, {"use", true}});
			return;
		}
		if (target.HasAttribute("drum-map"))
		{
			m_binding.send("track.set", {{"track", track}, {"drumMap", idAttribute(target, "drum-map")}});
			return;
		}
		const Json* map = activeMap();
		if (action == "remove" && map != nullptr)
		{
			m_binding.send("drumMap.remove", {{"map", map->at("id")}});
			return;
		}
		Json parameters = {{"track", track}};
		if (action == "copy" && map != nullptr)
			parameters["copy"] = map->at("id");
		m_binding.send("drumMap.add", parameters);
	}

	// A drum sound's setting typed into the list: its name, snap (a note value), I-note and O-note (a pitch name or
	// number) or channel (1-16, or Any).
	void KeyEditor::editSound(int pitch, const std::string& field, const std::string& text)
	{
		const Json* map = activeMap();
		if (map == nullptr)
			return;
		Json sound = {{"pitch", pitch}};
		if (field == "name")
		{
			sound["name"] = text;
		}
		else if (field == "snap")
		{
			if (!engine::midi::noteValueFromString(text))
				return;
			sound["snap"] = text;
		}
		else if (field == "iNote" || field == "oNote")
		{
			const std::optional<int> note = parsePitch(text);
			if (!note)
				return;
			sound[field] = *note;
		}
		else if (field == "output")
		{
			// The Output chooser's value: "" or "Default" for the track's output, else the port's key or the
			// instrument's channel id (p. 1238).
			const std::string output = text.empty() || text == "Default" ? std::string() : text;
			// Filling the chooser after the map changed elsewhere sends a change too, with the value the map has:
			// not a choice, and sending it back would only announce the same map again.
			if (output == map->at("sounds").at(static_cast<size_t>(pitch)).at("output").get<std::string>())
				return;
			sound["output"] = output;
		}
		else if (field == "channel")
		{
			int channel = 0; // Any
			try
			{
				channel = std::stoi(text);
			}
			catch (const std::exception&)
			{
				channel = 0;
			}
			if (channel < 0 || channel > 16)
				return;
			sound["channel"] = channel == 0 ? Json(nullptr) : Json(channel - 1);
		}
		else
		{
			return;
		}
		m_binding.send("drumMap.set", {{"map", map->at("id")}, {"sounds", Json::array({sound})}});
	}
}
