// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/listeditor.h"
#include "ui/localization.h"

#include "engine/midi/articulationmaps.h"
#include "engine/midi/chords.h"
#include "engine/midi/controllernames.h"
#include "engine/midi/functions.h"
#include "engine/midi/harmony.h"
#include "engine/midi/midivalues.h"
#include "engine/midi/quantizesettings.h"
#include "engine/time/tempomap.h"
#include "platform/log.h"
#include "ui/articulationnames.h"
#include "ui/canvas.h"
#include "ui/controllerlanes.h"
#include "ui/cursors.h"
#include "ui/stringtable.h"
#include "ui/timeformat.h"
#include "ui/trackloop.h"
#include "ui/wheel.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		constexpr double g_maxVelocity = 127.0;
		constexpr int64_t g_minVelocity = 1; // a note on with velocity 0 is a note off
		constexpr double g_maxController = 4294967295.0;
		constexpr int64_t g_bendCenter = 8192;
		constexpr int64_t g_maxBank = 16383; // MIDI's bank select: 14 bits
		// A registered or assignable controller's number and data entry: 14 bits (p. 1165).
		constexpr int64_t g_maxParameter = 16383;
		constexpr int g_feedbackVelocity = 100; // Acoustic Feedback's, as the key editor's
		constexpr float g_edge = 6.0F;          // dp at a note's end where the object selection tool resizes it
		// The event display's zoom (#719, reference manual p. 101), as the project window's: it shows at least a
		// sixteenth note; TimelineZoom has the ruler drag's and the wheel's steps.
		constexpr int64_t g_minView = time::g_ticksPerQuarter / 4;

		// What the root hears in the bubble phase.
		constexpr std::array<Rml::EventId, 7> g_events = {Rml::EventId::Mousedown, Rml::EventId::Mousemove,
			Rml::EventId::Click, Rml::EventId::Change, Rml::EventId::Drag, Rml::EventId::Dragend,
			Rml::EventId::Mousescroll};

		// The event types, as controller.add names them, with the strings of the list's names (p. 1253), in the
		// filters bar's order.
		constexpr std::array<std::pair<const char*, const char*>, 14> g_types = {{
			{"note", "listEditor.type.note"},
			{"controller", "listEditor.type.controller"},
			{"registered", "listEditor.type.registered"},
			{"assignable", "listEditor.type.assignable"},
			{"program", "listEditor.type.program"},
			{"channelPressure", "listEditor.type.channelPressure"},
			{"polyPressure", "listEditor.type.polyPressure"},
			{"pitchBend", "listEditor.type.pitchBend"},
			{"sysEx", "listEditor.type.sysEx"},
			{"articulation", "listEditor.type.articulation"}, // directions (#1112, p. 1291), which have no channel
			{"text", "listEditor.type.text"}, // a MIDI file's meta events (#719), which have no channel either
			{"lyrics", "listEditor.type.lyrics"},
			{"smf", "listEditor.type.smf"},
			{"dynamics", "listEditor.type.dynamics"}, // dynamics symbols (#737, p. 1177), without a channel
		}};

		// The filters bar and the Insert Event Type menu, one item per event type (p. 1253): the table names them.
		// The filters bar hides and shows a type's events, so the list of them drops the directions that the
		// Articulations lane adds.
		constexpr std::array<const char*, 14> g_typeFilters = {{
			R"(<button class="list-filter" event-type="note" data-i18n="listEditor.type.note"/>)",
			R"(<button class="list-filter" event-type="controller" data-i18n="listEditor.type.controller"/>)",
			R"(<button class="list-filter" event-type="registered" data-i18n="listEditor.type.registered"/>)",
			R"(<button class="list-filter" event-type="assignable" data-i18n="listEditor.type.assignable"/>)",
			R"(<button class="list-filter" event-type="program" data-i18n="listEditor.type.program"/>)",
			R"(<button class="list-filter" event-type="channelPressure" )"
			R"(data-i18n="listEditor.type.channelPressure"/>)",
			R"(<button class="list-filter" event-type="polyPressure" data-i18n="listEditor.type.polyPressure"/>)",
			R"(<button class="list-filter" event-type="pitchBend" data-i18n="listEditor.type.pitchBend"/>)",
			R"(<button class="list-filter" event-type="sysEx" data-i18n="listEditor.type.sysEx"/>)",
			R"(<button class="list-filter" event-type="articulation" data-i18n="listEditor.type.articulation"/>)",
			R"(<button class="list-filter" event-type="text" data-i18n="listEditor.type.text"/>)",
			R"(<button class="list-filter" event-type="lyrics" data-i18n="listEditor.type.lyrics"/>)",
			R"(<button class="list-filter" event-type="smf" data-i18n="listEditor.type.smf"/>)",
			R"(<button class="list-filter" event-type="dynamics" data-i18n="listEditor.type.dynamics"/>)",
		}};
		constexpr std::array<const char*, 13> g_typeItems = {{
			R"(<menuitem type="toggle" insert-type="note" data-i18n="listEditor.type.note"/>)",
			R"(<menuitem type="toggle" insert-type="controller" data-i18n="listEditor.type.controller"/>)",
			R"(<menuitem type="toggle" insert-type="registered" data-i18n="listEditor.type.registered"/>)",
			R"(<menuitem type="toggle" insert-type="assignable" data-i18n="listEditor.type.assignable"/>)",
			R"(<menuitem type="toggle" insert-type="program" data-i18n="listEditor.type.program"/>)",
			R"(<menuitem type="toggle" insert-type="channelPressure" )"
			R"(data-i18n="listEditor.type.channelPressure"/>)",
			R"(<menuitem type="toggle" insert-type="polyPressure" )"
			R"(data-i18n="listEditor.type.polyPressure"/>)",
			R"(<menuitem type="toggle" insert-type="pitchBend" data-i18n="listEditor.type.pitchBend"/>)",
			R"(<menuitem type="toggle" insert-type="sysEx" data-i18n="listEditor.type.sysEx"/>)",
			R"(<menuitem type="toggle" insert-type="text" data-i18n="listEditor.type.text"/>)",
			R"(<menuitem type="toggle" insert-type="lyrics" data-i18n="listEditor.type.lyrics"/>)",
			R"(<menuitem type="toggle" insert-type="smf" data-i18n="listEditor.type.smf"/>)",
			R"(<menuitem type="toggle" insert-type="dynamics" data-i18n="listEditor.type.dynamics"/>)",
		}};

		// The event list's columns (p. 1251-1252) after Type.
		constexpr std::array<const char*, 8> g_columnHeaders = {{
			R"(<span class="list-cell" field="start" data-i18n="listEditor.column.start"/>)",
			R"(<span class="list-cell" field="end" data-i18n="listEditor.column.end"/>)",
			R"(<span class="list-cell" field="length" data-i18n="listEditor.column.length"/>)",
			R"(<span class="list-cell" field="subtype" data-i18n="listEditor.column.subtype"/>)",
			R"(<span class="list-cell" field="value" data-i18n="listEditor.column.value"/>)",
			R"(<span class="list-cell" field="secondary" data-i18n="listEditor.column.secondary"/>)",
			R"(<span class="list-cell" field="channel" data-i18n="listEditor.column.channel"/>)",
			R"(<span class="list-cell" field="attributes" data-i18n="listEditor.column.attributes"/>)",
		}};
		// Those columns' fields, for the empty row under the events.
		constexpr std::array<const char*, 8> g_fields = {
			{"start", "end", "length", "subtype", "value", "secondary", "channel", "attributes"}};

		// The Event Colors menu's schemes (pp. 1133-1134), as editor.set's eventColors names them.
		constexpr std::array<std::pair<const char*, const char*>, 8> g_eventColors = {{
			{"velocity", "listEditor.colors.velocity"},
			{"pitch", "listEditor.colors.pitch"},
			{"channel", "listEditor.colors.channel"},
			{"part", "listEditor.colors.part"},
			{"gridMatch", "listEditor.colors.gridMatch"},
			{"soundSlot", "listEditor.colors.soundSlot"},
			{"voice", "listEditor.colors.voice"},
			{"scaleChords", "listEditor.colors.scaleChords"},
		}};

		// The Focus menu (p. 1250).
		constexpr std::array<std::pair<const char*, const char*>, 4> g_focuses = {{
			{"none", "listEditor.focus.none"},
			{"type", "listEditor.focus.type"},
			{"subtype", "listEditor.focus.subtype"},
			{"channel", "listEditor.focus.channel"},
		}};

		constexpr std::array<const char*, 11> g_lengths = {
			"link", "1/1", "1/2", "1/4", "1/8", "1/16", "1/32", "1/64", "1/4T", "1/8T", "1/16T"};

		// Whether events of the type are a MIDI file's meta events, which play nothing.
		bool isMeta(const std::string& type)
		{
			return type == "text" || type == "lyrics" || type == "smf";
		}

		// Whether events of the type have a MIDI channel: SysEx, directions, dynamics and meta events
		// don't.
		bool hasChannel(const std::string& type)
		{
			return type != "sysEx" && type != "articulation" && type != "dynamics" && !isMeta(type);
		}

		// Bytes typed as two hexadecimal digits each, separated by spaces, as hex() shows them; none for anything
		// else.
		std::optional<std::vector<int>> parseHex(const std::string& typed)
		{
			Rml::StringList parts;
			Rml::StringUtilities::ExpandString(parts, typed, ' ');
			std::vector<int> bytes;
			for (const std::string& each : parts)
			{
				if (each.empty())
					continue;
				char* end = nullptr;
				const long byte = std::strtol(each.c_str(), &end, 16);
				if (each.size() > 2 || end == nullptr || *end != 0)
					return std::nullopt;
				bytes.push_back(static_cast<int>(byte));
			}
			return bytes;
		}

		// The string that names an event type, empty for a type that has none.
		const char* typeMessageId(const std::string& type)
		{
			for (const auto& [name, label] : g_types)
				if (type == name)
					return label;
			return "";
		}

		// That name as RML, for a button, a menu item or a cell: nothing for a type the list doesn't name.
		std::string typeName(const StringTable& strings, const std::string& type)
		{
			const char* id = typeMessageId(type);
			return id[0] == 0 ? std::string() : Rml::StringUtilities::EncodeRml(strings.text(id));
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

		Rml::Element* closest(Rml::Element* element, const char* name, const Rml::Element* stop)
		{
			for (; element != nullptr && element != stop; element = element->GetParentNode())
				if (element->IsClassSet(name))
					return element;
			return nullptr;
		}

		// The button the element is in, or null: a click on a button's icon hears the icon.
		Rml::Element* buttonOf(Rml::Element* element)
		{
			while (element != nullptr && element->GetTagName() != "button")
				element = element->GetParentNode();
			return element;
		}

		// The list editor's own tools: the project window's toolbar entries name them.
		constexpr std::array<const char*, 6> g_toolItems = {{
			R"(<button class="list-tool" list-tool="objectSelection" data-i18n-title="toolbar.objectSelection" )"
			R"(data-i18n="toolbar.objectSelection"/>)",
			R"(<button class="list-tool" list-tool="draw" data-i18n-title="toolbar.draw" data-i18n="toolbar.draw"/>)",
			R"(<button class="list-tool" list-tool="erase" data-i18n-title="toolbar.erase" )"
			R"(data-i18n="toolbar.erase"/>)",
			R"(<button class="list-tool" list-tool="trim" data-i18n-title="toolbar.trim" data-i18n="toolbar.trim"/>)",
			R"(<button class="list-tool" list-tool="mute" data-i18n-title="toolbar.mute" data-i18n="toolbar.mute"/>)",
			R"(<button class="list-tool" list-tool="zoom" data-i18n-title="toolbar.zoom" data-i18n="toolbar.zoom"/>)",
		}};
		// The toolbar's Nudge section's buttons (p. 1246): what a click on each nudges, with its tooltip and icon. The
		// project window's toolbar has the same nudges.
		constexpr std::array<const char*, 6> g_nudgeItems = {{
			R"(<button list-nudge="startLeft" class="icon-only" data-i18n-title="toolbar.nudgeStartLeft">)"
			R"(<svg class="icon" src="../icons/nudge-start-left.svg"/></button>)",
			R"(<button list-nudge="startRight" class="icon-only" data-i18n-title="toolbar.nudgeStartRight">)"
			R"(<svg class="icon" src="../icons/nudge-start-right.svg"/></button>)",
			R"(<button list-nudge="left" class="icon-only" data-i18n-title="toolbar.moveLeft">)"
			R"(<svg class="icon" src="../icons/nudge-move-left.svg"/></button>)",
			R"(<button list-nudge="right" class="icon-only" data-i18n-title="toolbar.moveRight">)"
			R"(<svg class="icon" src="../icons/nudge-move-right.svg"/></button>)",
			R"(<button list-nudge="endLeft" class="icon-only" data-i18n-title="toolbar.nudgeEndLeft">)"
			R"(<svg class="icon" src="../icons/nudge-end-left.svg"/></button>)",
			R"(<button list-nudge="endRight" class="icon-only" data-i18n-title="toolbar.nudgeEndRight">)"
			R"(<svg class="icon" src="../icons/nudge-end-right.svg"/></button>)",
		}};

		// The menu items that name those entries, which the table's text goes into as the document loads.
		constexpr std::array<const char*, 4> g_focusItems = {{
			R"(<menuitem type="toggle" focus="none" data-i18n="listEditor.focus.none"/>)",
			R"(<menuitem type="toggle" focus="type" data-i18n="listEditor.focus.type"/>)",
			R"(<menuitem type="toggle" focus="subtype" data-i18n="listEditor.focus.subtype"/>)",
			R"(<menuitem type="toggle" focus="channel" data-i18n="listEditor.focus.channel"/>)",
		}};
		constexpr std::array<const char*, 8> g_colorItems = {{
			R"(<menuitem type="toggle" event-colors="velocity" data-i18n="listEditor.colors.velocity"/>)",
			R"(<menuitem type="toggle" event-colors="pitch" data-i18n="listEditor.colors.pitch"/>)",
			R"(<menuitem type="toggle" event-colors="channel" data-i18n="listEditor.colors.channel"/>)",
			R"(<menuitem type="toggle" event-colors="part" data-i18n="listEditor.colors.part"/>)",
			R"(<menuitem type="toggle" event-colors="gridMatch" data-i18n="listEditor.colors.gridMatch"/>)",
			R"(<menuitem type="toggle" event-colors="soundSlot" data-i18n="listEditor.colors.soundSlot"/>)",
			R"(<menuitem type="toggle" event-colors="voice" data-i18n="listEditor.colors.voice"/>)",
			R"(<menuitem type="toggle" event-colors="scaleChords" data-i18n="listEditor.colors.scaleChords"/>)",
		}};
		constexpr std::array<const char*, 5> g_formatItems = {{
			R"(<menuitem type="toggle" list-format="barsBeats" data-i18n="timeFormat.barsBeats"/>)",
			R"(<menuitem type="toggle" list-format="seconds" data-i18n="timeFormat.seconds"/>)",
			R"(<menuitem type="toggle" list-format="timecode" data-i18n="timeFormat.timecode"/>)",
			R"(<menuitem type="toggle" list-format="samples" data-i18n="timeFormat.samples"/>)",
			R"(<menuitem type="toggle" list-format="userFrames" data-i18n="timeFormat.userFrames"/>)",
		}};
		constexpr std::array<const char*, 5> g_nudgeFormatItems = {{
			R"(<menuitem nudge-format="barsBeats" data-i18n="timeFormat.barsBeats"/>)",
			R"(<menuitem nudge-format="seconds" data-i18n="timeFormat.seconds"/>)",
			R"(<menuitem nudge-format="timecode" data-i18n="timeFormat.timecode"/>)",
			R"(<menuitem nudge-format="samples" data-i18n="timeFormat.samples"/>)",
			R"(<menuitem nudge-format="userFrames" data-i18n="timeFormat.userFrames"/>)",
		}};
		constexpr std::array<const char*, 8> g_snapTypeItems = {{
			R"(<menuitem snap-type="grid" data-i18n="snapType.grid"/>)",
			R"(<menuitem snap-type="gridRelative" data-i18n="snapType.gridRelative"/>)",
			R"(<menuitem snap-type="events" data-i18n="snapType.events"/>)",
			R"(<menuitem snap-type="shuffle" data-i18n="snapType.shuffle"/>)",
			R"(<menuitem snap-type="cursor" data-i18n="snapType.cursor"/>)",
			R"(<menuitem snap-type="gridCursor" data-i18n="snapType.gridCursor"/>)",
			R"(<menuitem snap-type="eventsCursor" data-i18n="snapType.eventsCursor"/>)",
			R"(<menuitem snap-type="eventsGridCursor" data-i18n="snapType.eventsGridCursor"/>)",
		}};

		void setClass(Rml::Element* element, const char* name, bool set)
		{
			if (element != nullptr && element->IsClassSet(name) != set)
				element->SetClass(name, set);
		}

		// Returns whether the text changed.
		bool setText(Rml::Element* element, const std::string& text)
		{
			const std::string rml = Rml::StringUtilities::EncodeRml(text);
			if (element == nullptr || element->GetInnerRML() == rml)
				return false;
			element->SetInnerRML(rml);
			return true;
		}

		void setAttribute(Rml::Element* element, const char* name, const std::string& value)
		{
			if (element != nullptr && attribute(*element, name) != value)
				element->SetAttribute(name, value);
		}

		void setChecked(Rml::Element& item, bool checked)
		{
			if (checked && !item.HasAttribute("checked"))
				item.SetAttribute("checked", "");
			else if (!checked && item.HasAttribute("checked"))
				item.RemoveAttribute("checked");
		}

		Rml::Property percent(double value)
		{
			return {static_cast<float>(value), Rml::Unit::PERCENT};
		}

		Rml::Property dp(double value)
		{
			return {static_cast<float>(value), Rml::Unit::DP};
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

		// Controller values and pressure in MIDI 1.0's 0-127, pitch bend in -8192 to 8191, and back; the to* ones
		// are shared with the key editor's info line (ui/controllerlanes.h).
		double fromMidi1(int64_t value)
		{
			return engine::midi::controllerFromMidi1(static_cast<uint8_t>(std::clamp<int64_t>(value, 0, 127))) /
				g_maxController;
		}

		double fromBend(int64_t value)
		{
			return engine::midi::pitchBendFromMidi1(
					   static_cast<uint16_t>(std::clamp<int64_t>(value + g_bendCenter, 0, (2 * g_bendCenter) - 1))) /
				g_maxController;
		}

		// A registered or assignable controller's value as its 14-bit data entry, and back.
		double fromParameter(int64_t value)
		{
			return engine::midi::scaleUp(static_cast<uint32_t>(std::clamp<int64_t>(value, 0, g_maxParameter)), 14, 32) /
				g_maxController;
		}

		std::string hex(const std::vector<int>& data)
		{
			std::string text;
			for (const int byte : data)
			{
				std::array<char, 4> digits{};
				std::snprintf(digits.data(), digits.size(), "%02X", byte);
				text += (text.empty() ? "" : " ") + std::string(digits.data());
			}
			return text;
		}
	}

	ListEditor::ListEditor(EngineBinding& binding, const StringTable& strings, Rml::Element& root, std::string view,
		std::function<int64_t()> playbackPosition, std::function<void(const std::string&, Rml::Element*)> runCommand)
		: m_binding(binding), m_strings(strings), m_userFrames(binding,
													  [this](int)
													  {
														  if (!m_project.empty())
															  show(m_project, m_view);
													  }),
		  m_names(binding,
			  [this]
			  {
				  if (!m_project.empty())
					  show(m_project, m_view);
			  }),
		  m_root(root.GetObserverPtr()), m_name(std::move(view)), m_playbackPosition(std::move(playbackPosition)),
		  m_runCommand(std::move(runCommand))
	{
		std::string tools;
		for (const char* item : g_toolItems)
			tools += item;
		std::string filters;
		for (const char* item : g_typeFilters)
			filters += item;
		// The Nudge section (p. 1246): the Nudge Settings with their menu, the points beside them that show the
		// buttons, and the six nudges of the selected events.
		std::string nudges;
		for (const char* item : g_nudgeItems)
			nudges += item;
		// The header, and the empty row under the events that drawing can start in, have the rows' columns.
		std::string header =
			R"(<span class="list-audition"/><span class="list-type" data-i18n="listEditor.column.type"/>)";
		for (const char* item : g_columnHeaders)
			header += item;
		std::string spacers = R"(<span class="list-audition"/><span class="list-type"/>)";
		for (const char* field : g_fields)
			spacers += std::string(R"(<span class="list-cell" field=")") + field + R"("/>)";
		// Select, Duplicate, the nudges and the arrow keys act on the focused list's events (app::AppUi).
		root.SetAttribute("focuszone", "listEditor");
		root.SetInnerRML(
			R"(<div class="toolbar list-editor-toolbar" data-i18n-help="help.listEditor.toolbar">)"
			// Solo Editor and its mode (p. 1191), as the key editor names them.
			R"(<button id="list-solo" class="icon-only" data-i18n-title="keyEditor.soloEditor">)"
			R"(<svg class="icon" src="../icons/track-solo.svg"/></button>)"
			R"(<button id="list-solo-mode" class="icon-only" menu="list-solo-menu" )"
			R"(data-i18n-title="keyEditor.soloEditorMode">)"
			R"(<svg class="icon" src="../icons/general-arrow-down.svg"/></button><span class="separator"/>)" +
			tools + R"(<span class="separator"/>)" + trackLoopControls() +
			R"(<span class="separator"/><button id="list-insert-type" menu="list-insert-type-menu" )"
			R"(data-i18n-title="listEditor.insertEventType"/><button id="list-length-quantize" )"
			R"(menu="list-length-menu" data-i18n-title="keyEditor.lengthQuantize"/>)"
			R"(<valuefield id="list-insert-velocity" min="1" max="127" default="100" step="1" decimals="0" )"
			R"(data-i18n-title="listEditor.insertVelocity"/><span class="separator"/>)" +
			R"(<button id="list-nudge-settings" menu="list-nudge-settings-menu" )"
			R"(data-i18n-title="listEditor.nudgeSettings" data-i18n="listEditor.nudgeSettings"/>)"
			R"(<button id="list-nudge-show" class="icon-only" data-i18n-title="listEditor.showNudgeButtons">)"
			R"(<svg class="icon" src="../icons/general-more.svg"/></button>)"
			R"(<div id="list-nudge-commands" class="nudge-commands hidden">)" +
			nudges + R"(</div>)" +
			R"(<button id="list-snap" command="edit.snap" type="toggle" class="icon-only" )"
			R"(data-i18n-title="toolbar.snap">)"
			R"(<svg class="icon" src="../icons/general-snap.svg"/></button>)"
			R"(<button id="list-snap-type" menu="list-snap-type-menu" data-i18n-title="toolbar.snapType"/>)"
			R"(<div id="list-quantize" class="toolbar-quantize"/>)"
			R"(<span class="separator"/><button id="list-event-colors" menu="list-event-colors-menu" )"
			R"(data-i18n-title="listEditor.eventColors"/>)"
			// The window zone controls (p. 1249): Show/Hide Value Display and Set up Window Layout.
			R"(<div class="spacer"/><button id="list-value-display" class="icon-only" layout="showValueDisplay" )"
			R"(data-i18n-title="listEditor.valueDisplayTip">)"
			R"(<svg class="icon" src="../icons/layout-right-zone.svg"/></button>)"
			R"(<button id="list-layout" class="icon-only" menu="list-layout-menu" )"
			R"(data-i18n-title="toolbar.windowLayout">)"
			R"(<svg class="icon" src="../icons/general-arrow-down.svg"/></button></div>)"
			// The status line (p. 1250): Mouse Time Position, Current Chord Display and Track Loop Start/End.
			R"(<div class="status-line list-editor-status"><span class="status-field" status="mouse" )"
			R"(data-i18n-title="listEditor.mousePosition" data-i18n-user=""/><span class="status-field" )"
			R"(status="chord" data-i18n-title="listEditor.chordDisplay" data-i18n-user=""/>)"
			R"(<span class="status-field" status="loopStart" data-i18n-title="listEditor.loopStart" )"
			R"(data-i18n-user=""/>)"
			R"(<span class="status-field" status="loopEnd" data-i18n-title="listEditor.loopEnd" data-i18n-user=""/>)"
			R"(</div>)"
			R"(<div class="toolbar list-editor-filters">)"
			R"(<button id="list-focus" menu="list-focus-menu" data-i18n-title="listEditor.focusTip"/>)" +
			filters + R"(</div><div class="list-editor-header list-row">)" + header +
			R"(<div class="list-event-lane"><ruler class="list-ruler"/><div class="ruler-track-loop"/>)"
			R"(<div class="part-border-flags"/>)"
			R"(<button class="ruler-format list-ruler-format icon-only" menu="list-ruler-format-menu" )"
			R"(data-i18n-title="toolbar.rulerFormat">)"
			R"(<svg class="icon" src="../icons/general-arrow-down.svg"/></button></div>)"
			R"(<div class="list-value-lane"/></div>)"
			R"(<div class="list-editor-events"><div class="list-editor-body"><div class="list-editor-rows"/>)"
			R"(<div class="list-row list-filler">)" +
			spacers +
			R"(<div class="list-event-lane"/><div class="list-value-lane"/></div></div>)"
			// The project cursor (p. 1245), over the body in the rows' columns, so that it lies on the ruler's axis.
			R"(<div class="list-row list-cursor-row">)" +
			spacers +
			R"(<div class="list-event-lane"><div class="part-border-lines"/><div class="project-cursor"/></div>)"
			R"(<div class="list-value-lane"/></div></div>)");
		localize(root, m_strings); // the toolbar's text, tooltips and help text (#52, #1869)
		// A type's filter hides and shows its events, and its tooltip says which (p. 1253). A tooltip is plain text,
		// not RML, so the type's name goes in as the table has it, not as typeName encodes it.
		Rml::ElementList typeFilters;
		root.QuerySelectorAll(typeFilters, ".list-filter");
		for (Rml::Element* button : typeFilters)
		{
			const char* type = typeMessageId(attribute(*button, "event-type"));
			if (type[0] != 0)
				setAttribute(button, "title", m_strings.text("listEditor.hideType", {{"type", m_strings.text(type)}}));
		}
		m_borders = std::make_unique<PartBorders>(m_binding,
			*root.QuerySelector(".list-editor-header .part-border-flags"),
			*root.QuerySelector(".list-cursor-row .part-border-lines"), [this](double ticks) { return snap(ticks); });
		// A right click in the ruler, also on a part border over it, opens the ruler time format menu too (pp. 69,
		// 1132).
		for (const char* selector : {".list-ruler", ".list-editor-header .part-border-flags"})
			if (Rml::Element* element = root.QuerySelector(selector))
				element->SetAttribute("contextmenu", "list-ruler-format-menu");
		// The menus go into the body, so that no zone clips them.
		Rml::ElementDocument* document = root.GetOwnerDocument();
		std::string types;
		for (const char* item : g_typeItems)
			types += item;
		// A note value reads the same in every language, and is user data for the audit; the quantize grid that a note
		// can follow does not (p. 1247).
		std::string lengths;
		for (const char* length : g_lengths)
			lengths += std::string(R"(<menuitem type="toggle" length=")") + length +
				(std::string(length) == "link" ? R"(" data-i18n="keyEditor.quantizeLink"/>)"
											   : R"(" data-i18n-user="">)" + std::string(length) + "</menuitem>");
		std::string focuses;
		for (const char* item : g_focusItems)
			focuses += item;
		std::string schemes;
		for (const char* item : g_colorItems)
			schemes += item;
		std::string formats;
		for (const char* item : g_formatItems)
			formats += item;
		// The Nudge Settings menu (pp. 1246, 62, 258, 267): the links, the nudge grid's own time format, and the step
		// of the format it follows, which showNudge appends after the last separator.
		std::string nudgeFormats;
		for (const char* item : g_nudgeFormatItems)
			nudgeFormats += item;
		// The Snap Type menu (p. 1247).
		std::string snapTypes;
		for (const char* item : g_snapTypeItems)
			snapTypes += item;
		// The articulations menu stays last (openArticulationMenu).
		for (const std::string& rml :
			{R"(<menu id="list-insert-type-menu">)" + types + "</menu>",
				R"(<menu id="list-length-menu">)" + lengths + "</menu>",
				R"(<menu id="list-focus-menu">)" + focuses +
					R"(<menuseparator/><menuitem submenu="presets">)"
					R"(<span data-i18n="listEditor.userPresets">User Presets</span>)"
					R"(<menu id="list-focus-presets-menu"/></menuitem>)"
					R"(<menuitem focus-setup="" data-i18n="editor.setup"/></menu>)",
				R"(<menu id="list-event-colors-menu">)" + schemes +
					R"(<menuitem event-colors-setup="" data-i18n="editor.setup"/></menu>)",
				std::string(R"(<menu id="list-layout-menu">)"
							R"(<menuitem type="toggle" layout="showFilters" data-i18n="listEditor.filters"/>)"
							R"(<menuitem type="toggle" layout="showStatusLine" data-i18n="windowLayout.statusLine"/>)"
							R"(<menuitem type="toggle" layout="showValueDisplay" data-i18n="listEditor.valueDisplay"/>)"
							R"(</menu>)"),
				std::string(R"(<menu id="list-ruler-format-menu">)" + formats + "</menu>)"),
				std::string(R"(<menu id="list-nudge-settings-menu">)"
							R"(<menuitem nudge-link="grid" data-i18n="nudge.linkGrid"/>)"
							R"(<menuitem nudge-link="primaryTimeFormat" )"
							R"(data-i18n="listEditor.linkToPrimaryTimeFormat"/>)"
							R"(<menuseparator/>)" +
					nudgeFormats + R"(<menuseparator/></menu>)"),
				std::string(R"(<menu id="list-snap-type-menu">)" + snapTypes + "</menu>"),
				std::string(R"(<menu id="list-solo-menu">)"
							R"(<menuitem type="toggle" solo-mode="allParts" data-i18n="keyEditor.soloAllParts"/>)"
							R"(<menuitem type="toggle" solo-mode="editingMode" data-i18n="keyEditor.soloFollowsMode"/>)"
							R"(</menu>)"),
				std::string(R"(<menu id="list-articulations-menu"/>)")})
		{
			const Rml::ElementPtr holder = document->CreateElement("div");
			holder->SetInnerRML(rml);
			Rml::Element* menu = document->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
			menu->AddEventListener(Rml::EventId::Click, this);
			m_menus.push_back(menu->GetObserverPtr());
			// A menu is made here, after the document loaded, so that the localization plugin didn't see it.
			localize(*menu, m_strings);
			if (!menu->HasAttribute("help"))
				menu->SetAttribute("help", m_strings.text("help.listEditor.menu"));
		}
		// The toolbar's Quantize section (p. 1247): Apply Quantize, the Quantize Presets menu, Soft Quantize On/Off and
		// Open Quantize Panel, which ui::QuantizePanel fills, with ids of its own in this document. Warp Quantize is
		// for audio events, which the list editor has none of.
		if (Rml::Element* quantize = root.QuerySelector("#list-quantize"))
		{
			m_quantizePanel = std::make_unique<QuantizePanel>(
				m_binding, m_strings, *quantize, QuantizePanel::Layout::Toolbar,
				[this](const std::string& command) { ListEditor::runCommand(command); },
				std::function<void(const std::string&, engine::Json)>(), std::function<void(int)>(), "list-quantize");
			if (Rml::Element* warp = document->GetElementById("list-quantize-warp"))
				warp->SetClass("hidden", true);
		}
		// The project's snap and nudge settings, which the toolbar's controls show and change (snap.set, nudge.set
		// make no undo step, so they come with their own events).
		for (const char* event : {"snap.changed", "nudge.changed"})
			m_subscriptions.push_back(m_binding.on(event,
				[this, alive = std::weak_ptr<bool>(m_alive), snap = std::string(event) == "snap.changed"](
					const engine::Event& data)
				{
					if (alive.expired())
						return;
					if (snap)
					{
						m_snap = engine::snapSettingsFrom(data.data, m_snap);
						m_snapHanded = m_binding.handed();
						showSnap();
					}
					else
					{
						m_nudge = engine::nudgeSettingsFrom(data.data, m_nudge);
						m_nudgeHanded = m_binding.handed();
						showNudge();
					}
				}));
		// The mouseup that ends a gesture goes to the window's context (listen), so that it ends wherever in the window
		// the mouse goes up. Past the window's edge RmlUi has no element to send the mouseup to; during a gesture the
		// body is a drag element (in-gesture), whose dragend comes wherever the button goes up.
		for (const Rml::EventId event : g_events)
			root.AddEventListener(event, this);
		// Before a text display takes Enter: Ctrl (Cmd) with it sets every selected event to the value (p. 1255).
		root.AddEventListener(Rml::EventId::Keydown, this, true);
		root.AddEventListener(Rml::EventId::Dblclick, this);
		// The keys going down and up anywhere in the window, which the document hears wherever the focus is: they
		// change the pointer while the mouse rests (#1857).
		if (Rml::ElementDocument* keys = root.GetOwnerDocument(); keys != nullptr)
		{
			keys->AddEventListener(Rml::EventId::Keydown, this);
			keys->AddEventListener(Rml::EventId::Keyup, this);
			m_keyDocument = keys->GetObserverPtr();
		}
		// The auditioning column follows the project cursor, and while playing the playback position.
		m_subscriptions.push_back(
			m_binding.on("transport.changed", [this](const engine::Event& event) { followTransport(event.data); }));
		m_binding.send("transport.get", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					followTransport(result.value);
			});
		// The project's primary time format (project.setTimeFormat, project.changed): the ruler, the columns and
		// the status line follow it while the view's timeFormat is "project" (pp. 69, 1132).
		m_subscriptions.push_back(m_binding.on("project.changed",
			[this](const engine::Event& event)
			{
				if (!event.data.contains("timeFormat"))
					return;
				const std::string format = event.data.at("timeFormat").get<std::string>();
				if (m_project.value("timeFormat", std::string()) == format)
					return;
				m_project["timeFormat"] = format;
				show(m_project, m_view);
			}));
		// The Event Colors menu's colors, which their setup dialogs change.
		const auto schemeColors = [this](const Json& colors)
		{
			m_schemeColors = colors;
			const Json project = m_project;
			const Json view = m_view;
			show(project, view);
		};
		m_subscriptions.push_back(m_binding.on("settings.changed",
			[schemeColors](const engine::Event& event)
			{
				const Json& values = event.data.at("values");
				if (const auto colors = values.find("ui.eventColors"); colors != values.end())
					schemeColors(*colors);
			}));
		m_binding.send("settings.get", {{"key", "ui.eventColors"}},
			[this, schemeColors, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok() && m_schemeColors.is_null()) // newer changes win
					schemeColors(result.value.at("value"));
			});
		// The Focus menu's User Presets (p. 1250): the user's rule editor presets, which midiRules.presetsChanged
		// announces; its Setup opens the rule editor.
		const auto presets = [this]
		{
			m_binding.send("midiRules.presets", Json::object(),
				[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (alive.expired() || !result.ok())
						return;
					m_presets = result.value.at("presets");
					// A preset that went, e.g. removed or renamed in the rule editor, can't stay applied: clear it
					// and its events, as No Focus does.
					if (!m_focusPreset.empty() &&
						std::none_of(m_presets.begin(), m_presets.end(),
							[this](const Json& preset)
							{
								return !preset.value("factory", false) &&
									preset.value("name", std::string()) == m_focusPreset;
							}))
					{
						m_focusPreset.clear();
						m_presetEvents.clear();
					}
					showFocusPresets();
					if (!m_focusPreset.empty())
						findPresetEvents();
					render();
				});
		};
		m_subscriptions.push_back(
			m_binding.on("midiRules.presetsChanged", [presets](const engine::Event&) { presets(); }));
		presets();
		// The MIDI SysEx Editor holds the old project's ids: OK would set whatever event has them in the new project.
		m_subscriptions.push_back(m_binding.on("project.reset",
			[this](const engine::Event&)
			{
				if (auto* dialog = dynamic_cast<Rml::ElementDocument*>(m_sysexEditor.get());
					dialog != nullptr && dialog->GetParentNode() != nullptr)
					dialog->Close();
				m_sysexEditor.reset();
			}));
	}

	void ListEditor::followTransport(const Json& status)
	{
		m_cursor = status.at("position").get<int64_t>();
		showCursor();
		if (!status.at("playing").get<bool>() || !m_playbackPosition)
			m_position.reset();
		else if (!m_position)
			m_position = m_binding.watch<int64_t>(m_root.get(), m_playbackPosition,
				[this](const int64_t& sample)
				{
					m_cursor = sample;
					return showCursor();
				});
	}

	ListEditor::~ListEditor()
	{
		// As the key editor does; sending may throw, which a destructor must not pass on.
		try
		{
			stopSound();
		}
		catch (const std::exception& error)
		{
			logging::warning("The list editor cannot end the note it plays: {}", error.what());
		}
		listen(false);
		if (Rml::Element* root = m_root.get())
		{
			for (const Rml::EventId event : g_events)
				root->RemoveEventListener(event, this);
			root->RemoveEventListener(Rml::EventId::Keydown, this, true);
			root->RemoveEventListener(Rml::EventId::Dblclick, this);
		}
		if (Rml::Element* document = m_keyDocument.get())
		{
			document->RemoveEventListener(Rml::EventId::Keydown, this);
			document->RemoveEventListener(Rml::EventId::Keyup, this);
		}
		for (const Rml::ObserverPtr<Rml::Element>& menu : m_menus)
			if (Rml::Element* element = menu.get())
			{
				element->RemoveEventListener(Rml::EventId::Click, this);
				if (Rml::Element* parent = element->GetParentNode())
					parent->RemoveChild(element);
			}
	}

	void ListEditor::show(const Json& project, const Json& view, uint64_t read)
	{
		m_project = project;
		m_view = view;
		m_parts.clear();
		m_rows.clear();
		if (!m_project.contains("tracks") || !m_view.contains("parts"))
			return;
		// Once per show: every cell's time and every typed one use it, and building it reads the tempo map.
		m_time = projectTime(m_project, m_userFrames.framesPerSecond());
		// The project's snap and nudge settings too, which the toolbar shows (snap.changed and nudge.changed bring
		// changes that make no project update). A view can come with a project read before the last of those events,
		// e.g. a selection's, and that project's settings are older then.
		if (read > m_snapHanded)
			m_snap = engine::snapSettingsFrom(m_project.value("snap", Json::object()), m_snap);
		if (read > m_nudgeHanded)
			m_nudge = engine::nudgeSettingsFrom(m_project.value("nudge", Json::object()), m_nudge);
		// A project read after the last nudge's answer has what the nudges did.
		if (m_nudgesOut == 0 && read > m_nudgeAnswered)
			m_nudged.clear();
		const TimeContext& time = m_time;
		std::map<uint64_t, const Json*> tracks;
		for (const Json& track : m_project.at("tracks"))
			tracks[track.at("id").get<uint64_t>()] = &track;
		const Json& editable = m_view.at("editable");
		const std::vector<std::pair<int64_t, const Json*>> chords = chordEventsOf(m_project, time);
		for (const Json& id : m_view.at("parts"))
			for (const Json& part : m_project.at("midiParts"))
			{
				if (part.at("id") != id)
					continue;
				const Json& track = *tracks.at(part.at("track").get<uint64_t>());
				const Json* map = trackArticulationMap(m_project, track.at("id").get<uint64_t>());
				const auto position = part.at("position").get<int64_t>();
				const Part item{id.get<uint64_t>(), ticksOf(track, position, time),
					ticksOf(track, position + part.at("length").get<int64_t>(), time),
					std::find(editable.begin(), editable.end(), id) != editable.end()};
				m_parts.push_back(item);
				const size_t first = m_rows.size();
				for (const Json& note : part.at("notes"))
				{
					Row row;
					row.part = item.id;
					row.track = track.at("id").get<uint64_t>();
					row.id = note.at("id").get<uint64_t>();
					row.type = "note";
					row.partStart = item.start;
					row.start = item.start + note.at("position").get<int64_t>();
					row.length = note.at("length").get<int64_t>();
					row.number = note.at("pitch").get<int>();
					row.value = note.at("velocity").get<double>();
					row.release = note.at("releaseVelocity").get<double>();
					row.channel = note.at("channel").get<int>();
					row.voice = note.value("voice", -1);
					row.articulations = note.value("articulations", std::vector<std::string>());
					row.muted = note.value("mute", false);
					row.unknown = unknownArticulations(map, row.articulations, "attribute");
					row.editable = item.editable;
					m_rows.push_back(row);
				}
				for (const Json& controller : part.at("controllers"))
				{
					Row row;
					row.part = item.id;
					row.track = track.at("id").get<uint64_t>();
					row.id = controller.at("id").get<uint64_t>();
					row.type = controller.at("type").get<std::string>();
					row.partStart = item.start;
					row.start = item.start + controller.at("position").get<int64_t>();
					row.number = controller.value("number", 0);
					row.value = controller.value("value", 0.0);
					row.channel = controller.value("channel", 0);
					if (controller.contains("bank"))
						row.bank = controller.at("bank").get<int>();
					row.data = controller.value("data", std::vector<int>());
					row.articulation = controller.value("articulation", std::string());
					row.text = controller.value(row.type == "dynamics" ? "dynamics" : "text", std::string());
					row.reset = controller.value("reset", false);
					row.muted = controller.value("muted", false);
					row.unknown =
						row.type == "articulation" && unknownArticulations(map, {row.articulation}, "direction");
					row.editable = item.editable;
					m_rows.push_back(row);
				}
				eventColors(part, track, map, first, chords);
			}
		// In playback order (p. 1251): by time, notes first.
		std::stable_sort(m_rows.begin(), m_rows.end(),
			[](const Row& a, const Row& b)
			{
				return std::make_tuple(a.start, !a.isNote(), a.part, a.id) <
					std::make_tuple(b.start, !b.isNote(), b.part, b.id);
			});
		// While a selection that select() sent is unanswered, the view can be older than it, such as the editor.changed
		// of the selection before: the events stay as the mouse selected them, so that a move right after a Shift-click
		// moves them all, as in the key editor (#1817). The view after the answer has the selection sent, or a newer
		// one.
		if (m_selectionsOut == 0)
			m_selection = viewSelection();
		// Show Part Borders (p. 1143): with room after the last part, so that its end can be dragged to the right.
		m_borders->show(m_project, m_view, m_view.value("showPartBorders", false));
		const auto [partsFrom, partsTo] = partsRange();
		m_zoom.setRange(partsFrom, partsTo, g_minView);
		// The ruler lies on the event display's axis, which is linear in ticks, in quarter notes; its marks in the
		// view's time format are the real times at their positions, so that they follow the project's tempo
		// (pp. 1132, 69-70).
		if (auto* ruler = m_root ? dynamic_cast<Ruler*>(m_root->QuerySelector(".list-ruler")) : nullptr)
		{
			const TimeFormat format = editorTimeFormat(m_view, m_project);
			ruler->setScale(rulerScaleInQuarters(format, m_time));
			ruler->SetAttribute("format", timeFormatName(format));
		}
		// A user preset applied as the Focus filter (p. 1250) finds its events again as the events change.
		if (!m_focusPreset.empty())
			findPresetEvents();
		render();
	}

	// The filters bar's types and the Focus menu's filter, from the first selected event (p. 1250).
	bool ListEditor::shown(const Row& row, const Row* first) const
	{
		if (m_hidden.count(row.type) != 0)
			return false;
		if (!m_focusPreset.empty()) // a user preset's filters: only the events they find show
			return m_presetEvents.count(row.id) != 0;
		if (m_focus == "none" || first == nullptr)
			return true;
		const Row& focus = *first;
		if (m_focus == "channel") // SysEx and directions have no channel to focus on: everything shows
			return !hasChannel(focus.type) || (hasChannel(row.type) && row.channel == focus.channel);
		if (row.type != focus.type)
			return false;
		if (row.type == "articulation")
			return m_focus == "type" || row.articulation == focus.articulation;
		return m_focus == "type" || row.type == "sysEx" || row.type == "channelPressure" || row.type == "pitchBend" ||
			row.number == focus.number;
	}

	std::optional<int64_t> ListEditor::number(const Row& row, const std::string& field)
	{
		const std::string& type = row.type;
		if (field == "start")
			return row.start;
		if (field == "end" && row.isNote())
			return row.start + row.length;
		if (field == "length" && row.isNote())
			return row.length;
		if (field == "channel" && hasChannel(type))
			return row.channel + 1;
		if (field == "subtype")
		{
			if (type == "note" || type == "polyPressure" || type == "controller" || type == "program" ||
				type == "registered" || type == "assignable" || type == "smf") // an SMF event's meta type
				return row.number;
			if (type == "channelPressure")
				return controllerValueMidi1(row.value);
			if (type == "pitchBend")
				return pitchBendValueMidi1(row.value);
		}
		if (field == "value")
		{
			if (type == "note")
				return std::lround(row.value * g_maxVelocity);
			if (type == "controller" || type == "polyPressure")
				return controllerValueMidi1(row.value);
			if (type == "registered" || type == "assignable")
				return parameterValueMidi1(row.value);
			if (type == "program" && row.bank)
				return *row.bank;
		}
		if (field == "secondary" && type == "note")
			return std::lround(row.release * g_maxVelocity);
		return std::nullopt;
	}

	std::string ListEditor::text(const Row& row, const std::string& field) const
	{
		if (field == "attributes")
		{
			// SysEx's and SMF events' bytes, the text of text and lyrics, a direction's name, a note's attributes
			// (#1112, p. 1291).
			if (row.type == "sysEx" || row.type == "smf")
				return hex(row.data);
			if (row.type == "text" || row.type == "lyrics" || row.type == "dynamics")
				return row.text;
			if (row.type == "articulation")
				return row.articulation + (row.reset ? " (Reset)" : "");
			return joinNames(row.articulations);
		}
		const std::optional<int64_t> value = number(row, field);
		if (!value)
			return "";
		const TimeContext& time = m_time;
		const TimeFormat format = editorTimeFormat(m_view, m_project); // the ruler's format (pp. 1132, 1251)
		if (field == "start" || field == "end")
			return formatTime(format, time.tempo.toSeconds(*value), time);
		if (field == "length")
			return formatLength(
				format, time.tempo.toSeconds(row.start), time.tempo.toSeconds(row.start + row.length), time);
		if (field == "subtype" && (row.type == "note" || row.type == "polyPressure"))
			return engine::midi::pitchName(static_cast<int>(*value)); // a pitch (p. 1252)
		return std::to_string(*value);
	}

	std::optional<int64_t> ListEditor::parse(const std::string& field, const std::string& text, const Row& row) const
	{
		const TimeContext& time = m_time;
		const std::string typed = Rml::StringUtilities::StripWhitespace(text);
		const TimeFormat format = editorTimeFormat(m_view, m_project); // the ruler's format (pp. 1132, 1251)
		if (field == "start" || field == "end")
		{
			const std::optional<double> seconds = parseTime(format, typed, time);
			return seconds ? std::optional<int64_t>(time.tempo.toTicks(*seconds)) : std::nullopt;
		}
		if (field == "length")
		{
			const double start = time.tempo.toSeconds(row.start);
			const std::optional<double> seconds = parseLength(format, typed, start, time);
			return seconds ? std::optional<int64_t>(time.tempo.toTicks(start + *seconds) - row.start) : std::nullopt;
		}
		char* end = nullptr;
		const int64_t value = std::strtoll(typed.c_str(), &end, 10);
		if (!typed.empty() && end != nullptr && *end == 0)
			return value;
		// A pitch can be a name, such as C3 or c3.
		const std::string name = Rml::StringUtilities::ToLower(typed);
		for (int pitch = 0; pitch < 128; ++pitch)
			if (Rml::StringUtilities::ToLower(engine::midi::pitchName(pitch)) == name)
				return pitch;
		return std::nullopt;
	}

	std::optional<double> ListEditor::bar(const Row& row)
	{
		if (!hasChannel(row.type)) // SysEx, directions and meta events have no value (p. 1253)
			return std::nullopt;
		if (row.type == "program")
			return row.number / g_maxVelocity;
		return row.value;
	}

	void ListEditor::render()
	{
		Rml::Element* root = m_root.get();
		if (root == nullptr)
			return;
		root->SetAttribute("tool", m_tool);
		// Set up Window Layout (pp. 1244, 1249): the style sheet hides what the view doesn't show.
		const bool filters = m_view.value("showFilters", true);
		const bool values = m_view.value("showValueDisplay", true);
		setClass(root, "no-filters", !filters);
		setClass(root, "no-value-display", !values);
		const bool status = m_view.value("showStatusLine", false);
		setClass(root, "no-status-line", !status);
		setClass(root->QuerySelector("#list-value-display"), "checked", values);
		setClass(root->QuerySelector("#list-solo"), "checked", m_view.value("soloEditor", false));
		showTrackLoop(*root, m_view, m_project, m_time);
		Rml::ElementList buttons;
		root->QuerySelectorAll(buttons, ".list-tool");
		for (Rml::Element* button : buttons)
			setClass(button, "checked", attribute(*button, "list-tool") == m_tool);
		buttons.clear();
		root->QuerySelectorAll(buttons, ".list-filter");
		for (Rml::Element* button : buttons)
			setClass(button, "checked", m_hidden.count(attribute(*button, "event-type")) != 0);
		const std::string length = m_view.value("lengthQuantize", std::string("link"));
		const auto label = [](Rml::Element* element, const std::string& text)
		{
			if (element != nullptr && element->GetInnerRML() != text)
				element->SetInnerRML(text);
		};
		label(root->QuerySelector("#list-insert-type"), typeName(m_strings, m_insertType));
		label(root->QuerySelector("#list-length-quantize"),
			length == "link" ? Rml::StringUtilities::EncodeRml(m_strings.text("keyEditor.quantizeLink")) : length);
		// A focus and an Event Colors scheme are fixed texts from the table; a focus preset's name is user data.
		Rml::Element* focus = root->QuerySelector("#list-focus");
		if (focus != nullptr)
		{
			std::string text;
			if (!m_focusPreset.empty())
				text = Rml::StringUtilities::EncodeRml(m_focusPreset);
			else
				for (const auto& [each, name] : g_focuses)
					if (m_focus == each)
						text = Rml::StringUtilities::EncodeRml(m_strings.text(name));
			label(focus, text);
			const bool user = !m_focusPreset.empty();
			if (user != focus->HasAttribute("data-i18n-user"))
			{
				if (user)
					focus->SetAttribute("data-i18n-user", "");
				else
					focus->RemoveAttribute("data-i18n-user");
			}
		}
		const std::string solo = m_view.value("soloEditorMode", std::string("allParts"));
		const std::string colors = m_view.value("eventColors", std::string("velocity"));
		for (const auto& [scheme, name] : g_eventColors)
			if (colors == scheme)
				label(root->QuerySelector("#list-event-colors"), Rml::StringUtilities::EncodeRml(m_strings.text(name)));
		// Not the Attributes column's menu, whose items are checked for its row (openArticulationMenu).
		for (const Rml::ObserverPtr<Rml::Element>& menu : m_menus)
			if (Rml::Element* element = menu.get(); element != nullptr && element != m_menus.back().get())
			{
				Rml::ElementList items;
				element->QuerySelectorAll(items, "menuitem");
				for (Rml::Element* item : items)
				{
					if (item->HasAttribute("event-colors-setup"))
					{
						// Part and Sound Slot have no setup (p. 1134).
						if (const bool none = colors == "part" || colors == "soundSlot";
							none != item->HasAttribute("disabled"))
						{
							if (none)
								item->SetAttribute("disabled", "");
							else
								item->RemoveAttribute("disabled");
						}
						continue;
					}
					const std::string layout = attribute(*item, "layout");
					const std::string format = timeFormatName(editorTimeFormat(m_view, m_project));
					setChecked(*item,
						attribute(*item, "insert-type") == m_insertType || attribute(*item, "length") == length ||
							(m_focusPreset.empty() && attribute(*item, "focus") == m_focus) ||
							(!m_focusPreset.empty() && attribute(*item, "focus-preset") == m_focusPreset) ||
							attribute(*item, "event-colors") == colors || attribute(*item, "list-format") == format ||
							attribute(*item, "solo-mode") == solo || (layout == "showFilters" && filters) ||
							(layout == "showValueDisplay" && values) || (layout == "showStatusLine" && status));
				}
			}
		setAttribute(root->QuerySelector("#list-insert-velocity"), "value",
			std::to_string(std::lround(m_view.value("insertVelocity", 100.0 / g_maxVelocity) * g_maxVelocity)));
		// The toolbar's Snap and Nudge sections show the project's settings.
		showSnap();
		showNudge();

		// The rows only change when events come, go or move; the values go into the elements there. The selection
		// only changes classes, so that the second click of a double click that edits a value finds its element.
		const std::vector<const Row*> selection = selectedRows();
		const Row* first = selection.empty() ? nullptr : selection.front();
		std::string rml;
		std::vector<time::Ticks> starts;
		std::vector<time::Ticks> lengths;
		std::map<uint64_t, std::string> devices; // the MIDI device of each track, for the controllers' names
		for (const Row& row : m_rows)
		{
			if (!shown(row, first))
				continue;
			// A controller the user named shows its name in the Type column, and every controller its name and number
			// as the tooltip (#1870); an unnamed one shows its type's name.
			std::string type = typeName(m_strings, row.type);
			std::string tooltip;
			if (!row.isNote())
			{
				const auto device = devices.try_emplace(row.track, ControllerNames::deviceOf(m_project, row.track));
				tooltip = m_names.label(row.type, row.number, device.first->second);
				if (const std::string name = m_names.name(row.type, row.number, device.first->second);
					!name.empty() && name != engine::midi::standardControllerName(row.type, row.number))
					type = Rml::StringUtilities::EncodeRml(name);
			}
			starts.push_back(row.start);
			lengths.push_back(row.isNote() ? row.length : 0);
			rml += R"(<div class="list-row)" + std::string(row.editable ? "" : " inactive") + R"(" part=")" +
				std::to_string(row.part) + (row.isNote() ? R"(" note=")" : R"(" controller=")") +
				std::to_string(row.id) + R"(" type=")" + row.type +
				R"("><span class="list-audition"><svg class="icon list-audition-arrow" )"
				R"(src="../icons/transport-play.svg"/></span><span class="list-type")" +
				// A controller's name and number are the engine's and the user's; the type's name is the table's.
				(tooltip.empty()
						? std::string()
						: R"( title=")" + Rml::StringUtilities::EncodeRml(tooltip) + R"(" data-i18n-user="")") +
				">" + type + "</span>";
			for (const char* field : g_fields)
			{
				// SysEx's bytes are edited in the MIDI SysEx Editor, which a click on them opens (p. 1255).
				const bool editable = row.editable &&
					(number(row, field) || (field == std::string("value") && row.type == "program") ||
						(field == std::string("attributes") &&
							(row.type == "articulation" || row.type == "dynamics" || row.isNote() ||
								isMeta(row.type))));
				const bool menu =
					field == std::string("attributes") && row.editable && (row.isNote() || row.type == "articulation");
				rml += std::string(R"(<textdisplay class="list-cell" field=")") + field + '"' +
					(editable ? "" : R"( disabled="")") +
					(menu ? R"( menu="list-articulations-menu" contextmenu="list-articulations-menu")" : "") + "/>";
				// A warning sign for a note's attributes and a direction that the track's map doesn't have (#1580,
				// p. 1291).
				if (field == std::string("attributes") && row.unknown)
					rml += R"(<svg class="icon warning articulation-warning" src="../icons/general-warning.svg" )"
						   R"(title=")" +
						Rml::StringUtilities::EncodeRml(m_strings.text("listEditor.notInArticulationMap")) + R"("/>)";
			}
			rml += R"(<div class="list-event-lane"><div class="list-event"/></div><div class="list-value-lane">)" +
				std::string(bar(row) ? R"(<div class="list-value"/>)" : "") + "</div></div>";
		}
		Rml::Element* rows = root->QuerySelector(".list-editor-rows");
		if (rows == nullptr)
			return;
		if (rml != m_rowsRml)
		{
			rows->SetInnerRML(rml);
			m_rowsRml = rml;
			m_atCursor = -1;
		}
		m_starts = std::move(starts); // the starts change without the rows' RML when an event moves in its place
		m_lengths = std::move(lengths);
		for (int i = 0; i < rows->GetNumChildren(); ++i)
		{
			Rml::Element* element = rows->GetChild(i);
			const Row* row = rowOf(element);
			if (row == nullptr)
				continue;
			setClass(element, "selected", selected(*row));
			setClass(element, "muted", row->muted);
			for (const char* field : g_fields)
				setAttribute(element->QuerySelector(std::string("textdisplay[field=") + field + "]"), "value",
					text(*row, field));
			if (Rml::Element* event = element->QuerySelector(".list-event"))
			{
				// The Event Colors menu's color, which is user data (CLAUDE.md, UI conventions); selected and muted
				// events and those of parts that aren't editable keep the style sheets' look.
				const std::string color = row->editable && !selected(*row) && !row->muted ? row->color : std::string();
				if (attribute(*event, "color") != color)
				{
					if (color.empty())
					{
						event->RemoveAttribute("color");
						event->RemoveProperty("background-color");
					}
					else
					{
						event->SetAttribute("color", color);
						event->SetProperty("background-color", color);
					}
				}
			}
			if (Rml::Element* value = element->QuerySelector(".list-value"))
			{
				const auto changed = m_values.find(row->key());
				const double width = changed != m_values.end() ? changed->second : bar(*row).value_or(0.0);
				value->SetProperty(Rml::PropertyId::Width, percent(width * 100.0));
			}
		}
		placeEvents();
		showCursor();
		if (Rml::Context* context = root->GetContext())
			context->RequestNextUpdate(0);
	}

	void ListEditor::placeEvents()
	{
		Rml::Element* root = m_root.get();
		const Rml::Element* rows = root != nullptr ? root->QuerySelector(".list-editor-rows") : nullptr;
		if (rows == nullptr)
			return;
		constexpr auto quarter = static_cast<double>(time::g_ticksPerQuarter);
		Rml::Element* ruler = root->QuerySelector(".list-ruler");
		setAttribute(ruler, "start", Rml::CreateString("%.17g", static_cast<double>(m_zoom.from()) / quarter));
		setAttribute(ruler, "end", Rml::CreateString("%.17g", static_cast<double>(m_zoom.to()) / quarter));
		const auto range = static_cast<double>(m_zoom.length());
		// The independent track loop in the ruler (p. 1142), as far as it shows there.
		if (Rml::Element* loop = root->QuerySelector(".ruler-track-loop"))
		{
			const auto share = [&](const char* field)
			{
				return std::clamp(
					static_cast<double>(m_view.value(field, int64_t{0}) - m_zoom.from()) / range, 0.0, 1.0);
			};
			const double left = share("trackLoopStart");
			const double right = share("trackLoopEnd");
			setClass(loop, "shown", m_view.value("trackLoop", false) && right > left);
			loop->SetProperty(Rml::PropertyId::Left, percent(left * 100.0));
			loop->SetProperty(Rml::PropertyId::Width, percent((right - left) * 100.0));
		}
		// The rows' elements are those of m_starts, in its order: the event display's is each one's first event.
		const int count = std::min(rows->GetNumChildren(), static_cast<int>(m_starts.size()));
		for (int i = 0; i < count; ++i)
		{
			const Rml::Element* lane = rows->GetChild(i)->QuerySelector(".list-event-lane");
			Rml::Element* event = lane != nullptr ? lane->GetFirstChild() : nullptr;
			if (event == nullptr)
				continue;
			const auto at = static_cast<size_t>(i);
			const double left = static_cast<double>(m_starts[at] - m_zoom.from()) / range * 100.0;
			event->SetProperty(Rml::PropertyId::Left, percent(left));
			if (m_lengths[at] > 0)
				event->SetProperty(Rml::PropertyId::Width, percent(static_cast<double>(m_lengths[at]) / range * 100.0));
		}
		m_borders->place(m_zoom.from(), m_zoom.to());
		placeCursor();
	}

	bool ListEditor::showCursor()
	{
		Rml::Element* root = m_root.get();
		const Rml::Element* rows = root != nullptr ? root->QuerySelector(".list-editor-rows") : nullptr;
		if (rows == nullptr)
			return false;
		// The rows shown are in playback order: the last one that starts at the cursor or before it.
		const time::Ticks cursor = m_time.tempo.toTicks(m_cursor, m_time.sampleRate);
		const bool line = placeCursor();
		const bool chord = showChord(cursor);
		const int at =
			static_cast<int>(std::upper_bound(m_starts.begin(), m_starts.end(), cursor) - m_starts.begin()) - 1;
		if (at == m_atCursor)
			return chord || line;
		if (Rml::Element* old = rows->GetChild(m_atCursor))
			old->SetClass("at-cursor", false);
		if (Rml::Element* row = rows->GetChild(at))
			row->SetClass("at-cursor", true);
		m_atCursor = at;
		return true;
	}

	bool ListEditor::placeCursor()
	{
		Rml::Element* line =
			m_root.get() != nullptr ? m_root.get()->QuerySelector(".list-cursor-row .project-cursor") : nullptr;
		if (line == nullptr)
			return false;
		const time::Ticks cursor = m_time.tempo.toTicks(m_cursor, m_time.sampleRate);
		const double share = static_cast<double>(cursor - m_zoom.from()) / static_cast<double>(m_zoom.length());
		if (share == m_cursorShare)
			return false;
		m_cursorShare = share;
		const bool off = share < 0.0 || share > 1.0;
		if (off && line->IsClassSet("off"))
			return false; // away as before: nothing to draw
		setClass(line, "off", off);
		line->SetProperty(Rml::PropertyId::Left, percent(share * 100.0));
		return true;
	}

	Rml::Element* ListEditor::statusField(const char* name) const
	{
		Rml::Element* root = m_root.get();
		if (root == nullptr || !m_view.value("showStatusLine", false))
			return nullptr;
		return root->QuerySelector(std::string(".list-editor-status .status-field[status=") + name + "]");
	}

	bool ListEditor::showChord(time::Ticks cursor)
	{
		Rml::Element* field = statusField("chord");
		if (field == nullptr)
			return false;
		// ponytail: every note per cursor move while the status line shows; an index by start if parts get huge.
		std::vector<int> pitches;
		for (const Row& row : m_rows)
			if (row.isNote() && row.start <= cursor && cursor < row.start + row.length)
				pitches.push_back(row.number);
		const std::optional<engine::midi::Chord> chord = engine::midi::recognizeChord(pitches);
		return setText(field, chord ? chord->name() : "");
	}

	void ListEditor::showMouse(const Rml::Event& event)
	{
		Rml::Element* lane = closest(event.GetTargetElement(), "list-event-lane", m_root.get());
		Rml::Element* field = lane != nullptr ? statusField("mouse") : nullptr;
		if (field == nullptr)
			return;
		const auto ticks = std::max<time::Ticks>(0, std::llround(ticksAt(event, *lane)));
		setText(field, formatTime(editorTimeFormat(m_view, m_project), m_time.tempo.toSeconds(ticks), m_time));
	}

	void ListEditor::showPointer(const Rml::Event& event)
	{
		const Rml::Element* root = m_root.get();
		if (root == nullptr)
			return;
		Rml::Element* under = event.GetTargetElement();
		if (event.GetId() == Rml::EventId::Keydown || event.GetId() == Rml::EventId::Keyup)
			if (Rml::Context* context =
					root->GetContext()) // the key's target is the focus; the pointer is under the mouse
				under = context->GetHoverElement();
		Rml::Element* shown = under != nullptr ? closest(under, "list-event", root) : nullptr;
		const Row* row = shown != nullptr ? rowOf(shown) : nullptr;
		bool copy = false;
		if (shown != nullptr && row != nullptr && m_tool == "objectSelection")
		{
			// At a note's end a drag resizes it, not copies (p. 1255): within g_edge of the end, on a note at least
			// three times as wide, as at the press (begin).
			const float ratio =
				root->GetContext() != nullptr ? root->GetContext()->GetDensityIndependentPixelRatio() : 1.0F;
			const float width = shown->GetBox().GetSize(Rml::BoxArea::Border).x;
			const float x = m_mouseX - shown->GetAbsoluteOffset(Rml::BoxArea::Border).x;
			const bool end = row->isNote() && width > 3 * g_edge * ratio && x >= width - (g_edge * ratio);
			copy = !end && heldModifiers(event).alt;
		}
		if (Rml::Element* old = m_pointerEvent.get(); old != nullptr && old != shown)
			old->RemoveAttribute("pointer");
		m_pointerEvent = shown != nullptr ? shown->GetObserverPtr() : Rml::ObserverPtr<Rml::Element>();
		if (shown != nullptr)
			setPointer(*shown, copy ? "copy" : "");
	}

	const ListEditor::Row* ListEditor::rowOf(Rml::Element* element) const
	{
		const Rml::Element* found = closest(element, "list-row", m_root.get());
		if (found == nullptr)
			return nullptr;
		const bool note = found->HasAttribute("note");
		const uint64_t part = idAttribute(*found, "part");
		const uint64_t id = idAttribute(*found, note ? "note" : "controller");
		for (const Row& row : m_rows)
			if (row.part == part && row.id == id && row.isNote() == note)
				return &row;
		return nullptr;
	}

	bool ListEditor::selected(const Row& row) const
	{
		return m_selection.count(row.key()) != 0;
	}

	std::vector<const ListEditor::Row*> ListEditor::selectedRows() const
	{
		std::vector<const Row*> rows;
		for (const Row& row : m_rows)
			if (selected(row))
				rows.push_back(&row);
		return rows;
	}

	double ListEditor::ticksAt(const Rml::Event& event, Rml::Element& lane) const
	{
		return ticksAt(event, lane.GetAbsoluteOffset(Rml::BoxArea::Border).x,
			std::max(lane.GetBox().GetSize(Rml::BoxArea::Border).x, 1.0F));
	}

	double ListEditor::ticksAt(const Rml::Event& event, float left, float width) const
	{
		return ticksAt(event.GetParameter("mouse_x", 0.0F), left, width);
	}

	double ListEditor::ticksAt(double x, float left, float width) const
	{
		return static_cast<double>(m_zoom.from()) + ((x - left) / width * static_cast<double>(m_zoom.length()));
	}

	void ListEditor::showRange(double ticks, double fraction, double length)
	{
		if (!m_zoom.showRange(ticks, fraction, length))
			return;
		// Only the events' places and the ruler change: the rows stay as they are.
		placeEvents();
		if (Rml::Context* context = m_root ? m_root->GetContext() : nullptr)
			context->RequestNextUpdate(0);
	}

	std::pair<int64_t, int64_t> ListEditor::partsRange() const
	{
		int64_t from = 0;
		int64_t to = 1;
		if (!m_parts.empty())
		{
			from = m_parts.front().start;
			to = m_parts.front().end;
			for (const Part& part : m_parts)
			{
				from = std::min(from, part.start);
				to = std::max(to, part.end);
			}
		}
		if (m_view.value("showPartBorders", false))
			to += PartBorders::room(from, to);
		return {from, to};
	}

	void ListEditor::zoomAround(double factor, double ticks, double fraction)
	{
		const std::pair<int64_t, int64_t> before{m_zoom.from(), m_zoom.length()};
		showRange(ticks, fraction, static_cast<double>(m_zoom.length()) * factor);
		recordZoom(before);
	}

	void ListEditor::zoomTo(double ticks, double to)
	{
		const std::pair<int64_t, int64_t> before{m_zoom.from(), m_zoom.length()};
		showRange(ticks, 0.0, to - ticks);
		recordZoom(before);
	}

	void ListEditor::recordZoom(const std::pair<int64_t, int64_t>& before)
	{
		if (before == std::pair<int64_t, int64_t>{m_zoom.from(), m_zoom.length()})
			return;
		m_zoomUndo.push_back(before);
		m_zoomRedo.clear();
	}

	std::optional<std::string> ListEditor::zoomAction(const std::string& command)
	{
		for (const char* action : {"in", "out", "full", "undo", "redo"})
			if (command == std::string("zoom.") + action)
				return action;
		return std::nullopt;
	}

	bool ListEditor::canZoom(const std::string& action) const
	{
		if (action == "undo" || action == "redo")
			return !(action == "undo" ? m_zoomUndo : m_zoomRedo).empty();
		return !m_parts.empty();
	}

	void ListEditor::zoom(const std::string& action)
	{
		if (!canZoom(action))
			return;
		if (action == "undo" || action == "redo")
		{
			auto& from = action == "undo" ? m_zoomUndo : m_zoomRedo;
			auto& to = action == "undo" ? m_zoomRedo : m_zoomUndo;
			const std::pair<int64_t, int64_t> shown = from.back();
			from.pop_back();
			to.emplace_back(m_zoom.from(), m_zoom.length());
			showRange(static_cast<double>(shown.first), 0.0, static_cast<double>(shown.second));
			return;
		}
		if (action == "full")
		{
			const auto [from, to] = partsRange();
			zoomTo(static_cast<double>(from), static_cast<double>(to));
			return;
		}
		// In or out by 2, around the project cursor, or around the middle of what shows while the cursor is outside it
		// (p. 101).
		const int64_t cursor = m_time.tempo.toTicks(m_cursor, m_time.sampleRate);
		const bool inside = cursor >= m_zoom.from() && cursor <= m_zoom.to();
		const auto from = static_cast<double>(m_zoom.from());
		const double at = inside ? static_cast<double>(cursor) : from + (static_cast<double>(m_zoom.length()) / 2.0);
		const double fraction = inside ? (at - from) / static_cast<double>(m_zoom.length()) : 0.5;
		zoomAround(action == "in" ? 0.5 : 2.0, at, fraction);
	}

	void ListEditor::wheel(Rml::Event& event)
	{
		Rml::Element* lane = closest(event.GetTargetElement(), "list-event-lane", m_root.get());
		const bool control = event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0;
		const bool shift = event.GetParameter("shift_key", 0) != 0;
		// The plain wheel scrolls the list.
		if (lane == nullptr || (!control && !shift))
			return;
		const float turned = wheelLines(event);
		const auto length = static_cast<double>(m_zoom.length());
		if (control)
		{
			// Around the time under the mouse.
			const float width = std::max(lane->GetBox().GetSize(Rml::BoxArea::Border).x, 1.0F);
			const double fraction = std::clamp(
				(event.GetParameter("mouse_x", 0.0F) - lane->GetAbsoluteOffset(Rml::BoxArea::Border).x) / width, 0.0F,
				1.0F);
			zoomAround(std::pow(TimelineZoom<int64_t>::g_wheelZoom, turned),
				static_cast<double>(m_zoom.from()) + (fraction * length), fraction);
		}
		else
		{
			showRange(static_cast<double>(m_zoom.from()) + (turned * TimelineZoom<int64_t>::g_wheelScroll * length),
				0.0, length);
		}
		event.StopPropagation();
	}

	int64_t ListEditor::grid() const
	{
		const std::string grid = m_project.value("quantize", Json::object()).value("grid", std::string("1/16"));
		return engine::midi::noteValueFromString(grid).value_or(engine::midi::NoteValue{}).ticks();
	}

	engine::SnapGrid ListEditor::snapGridOf(engine::GridFormat format) const
	{
		return gridOf(m_project, m_time, format);
	}

	engine::GridFormat ListEditor::primaryFormat() const
	{
		return primaryFormatOf(m_project, m_snap);
	}

	engine::GridFormat ListEditor::nudgeFormat() const
	{
		return engine::nudgeFormat(m_nudge, m_snap, primaryFormat());
	}

	engine::GridType ListEditor::nudgeGridType() const
	{
		return engine::nudgeGrid(m_nudge, m_snap, primaryFormat());
	}

	// A step of the grid at a position, in ticks: how far a nudge or, while snap is on, the mouse's snapping goes.
	int64_t ListEditor::snapStep(double ticks) const
	{
		const engine::GridFormat format = m_snap.on ? m_snap.format : engine::GridFormat::BarsBeats;
		const engine::GridType type = m_snap.on ? m_snap.grid() : engine::GridType::Quantize;
		const time::Samples at =
			time::toSamples(time::Position{time::TimeBase::Musical, static_cast<time::Ticks>(std::llround(ticks))},
				m_time.tempo, m_time.sampleRate);
		return time::toTicks(engine::gridStep(type, snapGridOf(format), at), m_time.tempo, m_time.sampleRate);
	}

	int64_t ListEditor::nudgeStep(int64_t at) const
	{
		return nudgeTicks(m_project, m_time, m_snap, m_nudge, at);
	}

	int64_t ListEditor::snap(double ticks, std::optional<double> from) const
	{
		if (m_snap.on)
		{
			// The project's snap settings (p. 1247): the grid of the format in use, or the other events' edges and
			// the cursor when near, as snap.position does.
			const auto samples = [this](double at)
			{
				return time::toSamples(
					time::Position{time::TimeBase::Musical, static_cast<time::Ticks>(std::llround(at))}, m_time.tempo,
					m_time.sampleRate);
			};
			engine::SnapTarget target;
			target.position = samples(ticks);
			if (from)
				target.from = samples(*from);
			target.cursor = m_cursor;
			target.range =
				static_cast<time::Samples>(std::llround(m_time.sampleRate / 10.0)); // as snap.position's default
			for (const Row& row : m_rows)
			{
				if (selected(row))
					continue;
				target.magnets.push_back(samples(static_cast<double>(row.start)));
				if (row.isNote())
					target.magnets.push_back(samples(static_cast<double>(row.start + row.length)));
			}
			return time::toTicks(
				engine::snap(m_snap, snapGridOf(m_snap.format), target), m_time.tempo, m_time.sampleRate);
		}
		const auto step = static_cast<double>(grid());
		return std::llround(std::round(ticks / step) * step);
	}

	int64_t ListEditor::lengthQuantize() const
	{
		const std::string length = m_view.value("lengthQuantize", std::string("link"));
		if (length == "link")
			return grid();
		return engine::midi::noteValueFromString(length).value_or(engine::midi::NoteValue{}).ticks();
	}

	const ListEditor::Part* ListEditor::partAt(int64_t ticks) const
	{
		const Part* found = nullptr;
		for (const Part& part : m_parts)
			if (part.editable && ticks >= part.start && ticks < part.end &&
				(found == nullptr || Json(part.id) == m_view.at("activePart")))
				found = &part;
		return found;
	}

	void ListEditor::setNudge(Json parameters)
	{
		m_binding.send("nudge.set", std::move(parameters));
	}

	// The points beside the Nudge Settings show the Nudge section's buttons, and hide them again (p. 1246).
	void ListEditor::showNudgeButtons(bool shown)
	{
		m_nudgeButtonsShown = shown;
		if (Rml::Element* root = m_root.get())
		{
			setClass(root->QuerySelector("#list-nudge-show"), "checked", shown);
			setClass(root->QuerySelector("#list-nudge-commands"), "hidden", !shown);
		}
	}

	// The Snap On/Off button and the Snap Type menu and button show the project's snap settings (p. 1247).
	void ListEditor::showSnap()
	{
		Rml::Element* root = m_root.get();
		if (root == nullptr)
			return;
		setClass(root->QuerySelector("#list-snap"), "checked", m_snap.on);
		Rml::Element* button = root->QuerySelector("#list-snap-type");
		const Rml::Element* menu = root->GetOwnerDocument()->GetElementById("list-snap-type-menu");
		if (menu == nullptr)
			return;
		const std::string chosen = engine::snapTypeName(m_snap.type);
		for (int i = 0; i < menu->GetNumChildren(); ++i)
		{
			Rml::Element* item = menu->GetChild(i);
			const bool is = attribute(*item, "snap-type") == chosen;
			setChecked(*item, is);
			if (is && button != nullptr)
				button->SetInnerRML(item->GetInnerRML());
		}
	}

	// The Nudge Settings menu (pp. 1246, 62, 258, 267): which link is on, its own time format, and the step of the
	// format that the nudge grid follows, as the grid type menu has the ruler's.
	void ListEditor::showNudge()
	{
		const Rml::Element* root = m_root.get();
		if (root == nullptr)
			return;
		Rml::Element* menu = root->GetOwnerDocument()->GetElementById("list-nudge-settings-menu");
		if (menu == nullptr)
			return;
		const engine::GridFormat format = nudgeFormat();
		const engine::GridType grid = nudgeGridType();
		std::vector<Rml::Element*> steps; // what this adds to the menu
		for (int i = 0; i < menu->GetNumChildren(); ++i)
		{
			Rml::Element* item = menu->GetChild(i);
			if (item->HasAttribute("nudge-grid"))
				steps.push_back(item);
			else if (item->HasAttribute("nudge-link"))
				setChecked(*item,
					attribute(*item, "nudge-link") == "grid"
						? m_nudge.source == engine::NudgeGridSource::SnapGrid
						: m_nudge.source == engine::NudgeGridSource::PrimaryTimeFormat);
			else if (item->HasAttribute("nudge-format"))
				setChecked(*item,
					m_nudge.source == engine::NudgeGridSource::Own &&
						attribute(*item, "nudge-format") == engine::gridFormatName(format));
		}
		for (Rml::Element* item : steps)
			menu->RemoveChild(item);
		for (const engine::GridType each : engine::gridTypes(format))
		{
			// Adapt to zoom is the view's, not a nudge grid (reference manual p. 107).
			if (each == engine::GridType::AdaptToZoom)
				continue;
			Rml::ElementPtr item = menu->GetOwnerDocument()->CreateElement("menuitem");
			item->SetAttribute("nudge-grid", engine::gridTypeName(each));
			item->SetInnerRML(Rml::StringUtilities::EncodeRml(m_strings.text(gridTypeMessageId(each))));
			setChecked(*item, each == grid);
			menu->AppendChild(std::move(item));
		}
	}

	// The Nudge section's buttons (p. 1246): they move the selected events, or resize the selected notes, by a step
	// of the nudge grid, as note.set and controller.set change their positions and lengths. A nudge goes on from where
	// the ones before it put the events, also before the rows show them (m_nudged), so that none of a quick
	// succession is lost.
	void ListEditor::nudge(const std::string& action)
	{
		// The selected events, each with its start and length as the last nudges left them.
		std::vector<std::tuple<const Row*, int64_t, int64_t>> rows;
		for (const Row* row : selectedRows())
			if (row->editable)
			{
				const auto nudged = m_nudged.find(row->id);
				rows.emplace_back(row, nudged != m_nudged.end() ? nudged->second.first : row->start,
					nudged != m_nudged.end() ? nudged->second.second : row->length);
			}
		if (rows.empty())
			return;
		const int64_t step = nudgeStep(std::get<1>(rows.front()));
		if (step <= 0)
			return;
		const int direction = (action == "startLeft" || action == "left" || action == "endLeft") ? -1 : 1;
		std::map<std::pair<uint64_t, std::string>, Json> changes;
		const bool move = action == "left" || action == "right";
		std::map<uint64_t, std::pair<int64_t, int64_t>> nudged;
		for (const auto& [row, from, length] : rows)
		{
			int64_t start = from;
			int64_t newLength = length;
			if (move)
			{
				start = row->partStart + std::max<int64_t>(from - row->partStart + (direction * step), 0);
			}
			else if (row->isNote())
			{
				// Nudge Start only moves the note's start, keeping its end (p. 1246): the new start stays within
				// the part and at least a tick before the end.
				if (action == "startLeft" || action == "startRight")
				{
					const int64_t end = from + length;
					start = std::clamp<int64_t>(
						from + (direction * step), row->partStart, std::max(end - 1, row->partStart));
					newLength = end - start;
				}
				else
				{
					newLength = std::max<int64_t>(length + (direction * step), 1);
				}
			}
			else
			{
				continue; // a controller event has no start or end to nudge
			}
			Json change = {{"id", row->id}};
			if (action != "endLeft" && action != "endRight")
				change["position"] = start - row->partStart;
			if (!move)
				change["length"] = newLength;
			nudged[row->id] = {start, newLength};
			changes[{row->part, row->isNote() ? "note.set" : "controller.set"}].push_back(std::move(change));
		}
		if (changes.empty())
			return;
		for (const auto& [id, values] : nudged)
			m_nudged[id] = values;
		++m_nudgesOut;
		edit(std::move(changes),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired())
					return;
				--m_nudgesOut;
				m_nudgeAnswered = m_binding.handed();
				if (!result.ok())
					m_nudged.clear(); // refused: the rows' values hold again
			});
	}

	void ListEditor::runCommand(const std::string& command)
	{
		if (m_runCommand)
			m_runCommand(command, m_root.get());
	}

	std::set<std::pair<uint64_t, uint64_t>> ListEditor::viewSelection() const
	{
		std::set<std::pair<uint64_t, uint64_t>> selection;
		for (const Json& selected : m_view.value("selection", Json::array()))
			selection.emplace(selected.at("part").get<uint64_t>(), selected.at("note").get<uint64_t>());
		for (const Json& selected : m_view.value("controllerSelection", Json::array()))
			selection.emplace(selected.at("part").get<uint64_t>(), selected.at("controller").get<uint64_t>());
		return selection;
	}

	void ListEditor::select(std::set<std::pair<uint64_t, uint64_t>> rows, bool show)
	{
		m_selection = std::move(rows);
		Json notes = Json::array();
		Json controllers = Json::array();
		for (const Row& row : m_rows)
			if (selected(row))
			{
				if (row.isNote())
					notes.push_back({{"part", row.part}, {"note", row.id}});
				else
					controllers.push_back({{"part", row.part}, {"controller", row.id}});
			}
		if (show)
			render(); // at once; editor.changed confirms it
		++m_selectionsOut;
		m_binding.send("editor.set",
			{{"editor", m_name}, {"selection", std::move(notes)}, {"controllerSelection", std::move(controllers)}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!result.ok())
					logging::warning("The list editor cannot select events: {}", result.error);
				if (alive.expired() || --m_selectionsOut != 0)
					return;
				// The engine's editor.changed comes before the answer: once all are answered, the view has the
				// selection the editor shows, unless the last one was refused. Then the view's selection shows again.
				if (std::set<std::pair<uint64_t, uint64_t>> shown = viewSelection(); shown != m_selection)
				{
					m_selection = std::move(shown);
					render();
				}
			});
	}

	void ListEditor::selectWhere(const EventFilter& filter)
	{
		const std::vector<const Row*> selection = selectedRows();
		const Row* first = selection.empty() ? nullptr : selection.front();
		std::set<std::pair<uint64_t, uint64_t>> rows;
		for (const Row& row : m_rows)
			if (row.editable && shown(row, first) && filter(row.start, row.start + row.length, selected(row)))
				rows.insert(row.key());
		select(std::move(rows));
	}

	void ListEditor::selectNeighbour(bool next, bool extend)
	{
		const std::vector<const Row*> selection = selectedRows();
		const Row* first = selection.empty() ? nullptr : selection.front();
		std::vector<const Row*> rows;
		std::vector<bool> chosen;
		for (const Row& row : m_rows)
			if (row.editable && shown(row, first))
			{
				rows.push_back(&row);
				chosen.push_back(selected(row));
			}
		const std::optional<size_t> found = neighbourOf(chosen, next);
		if (!found)
			return;
		const Row row = *rows.at(*found);
		std::set<std::pair<uint64_t, uint64_t>> keys;
		if (extend)
			keys = m_selection;
		keys.insert(row.key());
		select(std::move(keys));
		if (const Rml::Element* list = m_root ? m_root->QuerySelector(".list-editor-rows") : nullptr)
			for (int i = 0; i < list->GetNumChildren(); ++i)
				if (const Row* each = rowOf(list->GetChild(i)); each != nullptr && each->key() == row.key())
					list->GetChild(i)->ScrollIntoView(
						{Rml::ScrollAlignment::Nearest, Rml::ScrollAlignment::Nearest, Rml::ScrollBehavior::Instant});
		if (!row.isNote() || !m_view.value("acousticFeedback", false))
			return;
		stopSound();
		for (const Json& track : m_project.at("tracks"))
			if (track.at("id") == row.track && track.value("channel", Json()).is_number_unsigned())
			{
				m_sounding = std::make_pair(track.at("channel").get<uint64_t>(), row.number);
				injectNote(m_binding, m_sounding->first, row.number, g_feedbackVelocity, true);
			}
	}

	void ListEditor::stopSound()
	{
		if (const auto sounding = std::exchange(m_sounding, std::nullopt))
			injectNote(m_binding, sounding->first, sounding->second, 0, true);
	}

	void ListEditor::repeatSelected(int64_t count)
	{
		std::vector<MidiEvent> events;
		int64_t from = std::numeric_limits<int64_t>::max();
		int64_t to = std::numeric_limits<int64_t>::min();
		for (const Row* row : selectedRows())
			if (row->editable)
			{
				events.push_back({row->part, row->id, row->isNote()});
				from = std::min(from, row->start);
				to = std::max(to, row->start + row->length);
			}
		if (events.empty())
			return;
		// Controller events alone at one time have no length: a step of the quantize grid.
		sendCopies(m_binding, m_name, m_strings.text("undo.duplicate"),
			repeatsOf(m_project, events, to > from ? to - from : grid(), count));
	}

	void ListEditor::setView(Json parameters)
	{
		parameters["editor"] = m_name;
		m_binding.send("editor.set", std::move(parameters));
	}

	// Sends the changes, each part's note.* or controller.* command: one alone, so that an edit that changes nothing
	// counts as no change, several in a history.transaction named as the engine names its lone command, "Change notes"
	// or "Remove controllers", or for notes and controller events together "Change events", "Remove events" or "Add
	// events": a gesture keeps its undo name however many parts it reaches (#2138).
	void ListEditor::edit(
		std::map<std::pair<uint64_t, std::string>, Json> changes, std::function<void(const engine::Result&)> done)
	{
		Json commands = Json::array();
		bool notes = false;
		bool controllers = false;
		for (auto& [key, items] : changes)
		{
			const bool note = key.second.rfind("note.", 0) == 0;
			notes = notes || note;
			controllers = controllers || !note;
			commands.push_back({{"command", key.second},
				{"parameters", {{"part", key.first}, {note ? "notes" : "controllers", items}}}});
		}
		if (commands.size() == 1)
		{
			m_binding.send(commands[0].at("command").get<std::string>(), commands[0].at("parameters"), std::move(done));
		}
		else if (!commands.empty())
		{
			// Every command of a gesture does the same: add, remove or set. The step's name is a whole message per
			// combination, which other languages can put in their own order: undo.addEvents and the rest (#52).
			const std::string& command = changes.begin()->first.second;
			const std::string verb = command.substr(command.find('.') + 1);
			std::string action = "change";
			if (verb == "add")
				action = "add";
			else if (verb == "remove")
				action = "remove";
			std::string target = "Controllers";
			if (notes && controllers)
				target = "Events";
			else if (notes)
				target = "Notes";
			const std::string description = m_strings.text(std::string("undo.") + action + target);
			m_binding.send("history.transaction", {{"description", description}, {"commands", std::move(commands)}},
				std::move(done));
		}
	}

	// A value typed into the event list (p. 1254): for a selected event, every selected event that has the field
	// changes by as much (the subtype and the values only those of its type), with Ctrl (Cmd) to the same value.
	void ListEditor::editField(const Row& edited, const std::string& field, const std::string& typed)
	{
		if (field == "attributes")
		{
			std::map<std::pair<uint64_t, std::string>, Json> changes;
			if (edited.isNote())
			{
				// The note's attributes, names separated by commas; empty clears them (p. 1291).
				changes[{edited.part, "note.set"}].push_back({{"id", edited.id}, {"articulations", splitNames(typed)}});
				edit(std::move(changes));
			}
			else if (edited.type == "articulation")
			{
				// A direction's name, as the attributes column shows it.
				std::string name = typed;
				if (const std::string reset = " (Reset)";
					name.size() > reset.size() && name.compare(name.size() - reset.size(), reset.size(), reset) == 0)
					name.resize(name.size() - reset.size());
				if (!name.empty())
				{
					changes[{edited.part, "controller.set"}].push_back({{"id", edited.id}, {"articulation", name}});
					edit(std::move(changes));
				}
			}
			else if (edited.type == "text" || edited.type == "lyrics" || edited.type == "dynamics")
			{
				changes[{edited.part, "controller.set"}].push_back(
					{{"id", edited.id}, {edited.type == "dynamics" ? "dynamics" : "text", typed}});
				edit(std::move(changes));
			}
			else if (edited.type == "smf")
			{
				// The bytes in hexadecimal, as the column shows them (p. 1252).
				if (const std::optional<std::vector<int>> bytes = parseHex(typed))
				{
					changes[{edited.part, "controller.set"}].push_back({{"id", edited.id}, {"data", *bytes}});
					edit(std::move(changes));
				}
			}
			return;
		}
		if (field == "value" && edited.type == "program")
		{
			editBank(edited, typed);
			return;
		}
		const std::optional<int64_t> typedValue = parse(field, typed, edited);
		const std::optional<int64_t> was = number(edited, field);
		if (!typedValue || !was)
			return;
		std::vector<const Row*> rows = {&edited};
		if (selected(edited))
		{
			rows.clear();
			const bool sameType = field == "subtype" || field == "value" || field == "secondary";
			for (const Row* row : selectedRows())
				if (row->editable && number(*row, field) && (!sameType || row->type == edited.type))
					rows.push_back(row);
		}
		std::map<std::pair<uint64_t, std::string>, Json> changes;
		for (const Row* row : rows)
		{
			const std::optional<int64_t> current = number(*row, field);
			if (!current)
				continue;
			const int64_t value = m_ctrl ? *typedValue : *current + (*typedValue - *was);
			Json change = {{"id", row->id}};
			const std::string& type = row->type;
			if (field == "start")
				change["position"] = std::max<int64_t>(value - row->partStart, 0);
			else if (field == "end")
				change["length"] = std::max<int64_t>(value - row->start, 1);
			else if (field == "length")
				change["length"] = std::max<int64_t>(value, 1);
			else if (field == "channel")
				change["channel"] = std::clamp<int64_t>(value - 1, 0, 15);
			else if (field == "secondary")
				change["releaseVelocity"] = static_cast<double>(std::clamp<int64_t>(value, 0, 127)) / g_maxVelocity;
			else if (field == "value" && type == "note")
				change["velocity"] =
					static_cast<double>(std::clamp<int64_t>(value, g_minVelocity, 127)) / g_maxVelocity;
			else if (field == "value" && (type == "registered" || type == "assignable"))
				change["value"] = fromParameter(value);
			else if (field == "value" || type == "channelPressure")
				change["value"] = fromMidi1(value);
			else if (type == "pitchBend")
				change["value"] = fromBend(value);
			else if (type == "note")
				change["pitch"] = std::clamp<int64_t>(value, 0, 127);
			else if (type == "registered" || type == "assignable")
				change["number"] = std::clamp<int64_t>(value, 0, g_maxParameter);
			else
				change["number"] = std::clamp<int64_t>(value, 0, 127);
			changes[{row->part, row->isNote() ? "note.set" : "controller.set"}].push_back(change);
		}
		edit(std::move(changes));
	}

	// A program change's bank, typed into its Main Value: for a selected one, every selected program change takes it,
	// by as much as the typed one where both have a bank, with Ctrl (Cmd) the same; nothing typed takes the banks away.
	void ListEditor::editBank(const Row& edited, const std::string& typed)
	{
		const std::optional<int64_t> bank = parse("value", typed, edited);
		if (!bank && !Rml::StringUtilities::StripWhitespace(typed).empty())
			return;
		std::vector<const Row*> rows = {&edited};
		if (selected(edited))
			rows = selectedRows();
		std::map<std::pair<uint64_t, std::string>, Json> changes;
		for (const Row* row : rows)
		{
			if (!row->editable || row->type != "program")
				continue;
			Json value = nullptr;
			if (bank)
			{
				int64_t to = *bank;
				if (!m_ctrl && edited.bank && row->bank)
					to = *row->bank + (*bank - *edited.bank);
				value = std::clamp<int64_t>(to, 0, g_maxBank);
			}
			changes[{row->part, "controller.set"}].push_back({{"id", row->id}, {"bank", value}});
		}
		edit(std::move(changes));
	}

	// Draws an event of the Insert Event Type (p. 1254): a note of the length quantize's length and the insert
	// velocity on C3, the others with a middle value.
	void ListEditor::add(int64_t start, int64_t length)
	{
		const Part* part = partAt(start);
		if (part == nullptr)
			return;
		const int64_t position = start - part->start;
		if (m_insertType == "note")
		{
			m_binding.send("note.add",
				{{"part", part->id},
					{"notes",
						Json::array({{{"position", position}, {"length", std::max<int64_t>(length, 1)}, {"pitch", 60},
							{"velocity", m_view.value("insertVelocity", 100.0 / g_maxVelocity)}}})}});
			return;
		}
		Json controller = {{"position", position}, {"type", m_insertType}};
		if (m_insertType == "text" || m_insertType == "lyrics")
		{
			controller["text"] = "";
		}
		else if (m_insertType == "dynamics")
		{
			controller["dynamics"] = "mf";
		}
		else if (m_insertType == "smf")
		{
			controller["number"] = 0x7F; // sequencer-specific, the meta event meant for data of an application's own
		}
		else if (m_insertType == "sysEx")
		{
			controller["data"] = {0xF0, 0xF7};
		}
		else if (m_insertType == "program")
		{
			controller["number"] = 0;
		}
		else if (m_insertType == "pitchBend")
		{
			controller["value"] = 0.5;
		}
		else if (m_insertType == "registered" || m_insertType == "assignable")
		{
			controller["number"] = 0;
			controller["value"] = 0.5; // the middle of the data entry's 14 bits
		}
		else
		{
			controller["value"] = fromMidi1(64);
		}
		if (m_insertType == "controller")
		{
			controller["number"] = 1;
		}
		else if (m_insertType == "polyPressure")
		{
			controller["number"] = 60;
		}
		m_binding.send("controller.add", {{"part", part->id}, {"controllers", Json::array({controller})}});
	}

	void ListEditor::erase(const Row& row)
	{
		if (row.isNote())
			m_binding.send("note.remove", {{"part", row.part}, {"notes", Json::array({row.id})}});
		else
			m_binding.send("controller.remove", {{"part", row.part}, {"controllers", Json::array({row.id})}});
	}

	void ListEditor::toggleMute(const std::set<std::pair<uint64_t, uint64_t>>& rows)
	{
		std::map<std::pair<uint64_t, std::string>, Json> changes;
		for (const Row& row : m_rows)
		{
			if (!row.editable || rows.count(row.key()) == 0)
				continue;
			if (row.isNote())
				changes[{row.part, "note.set"}].push_back({{"id", row.id}, {"mute", !row.muted}});
			else
				changes[{row.part, "controller.set"}].push_back({{"id", row.id}, {"muted", !row.muted}});
		}
		edit(std::move(changes));
	}

	bool ListEditor::canErase() const
	{
		const std::vector<const Row*> rows = selectedRows();
		return std::any_of(rows.begin(), rows.end(), [](const Row* row) { return row->editable; });
	}

	void ListEditor::eraseSelected()
	{
		std::map<std::pair<uint64_t, std::string>, Json> changes;
		for (const Row* row : selectedRows())
			if (row->editable)
				changes[{row->part, row->isNote() ? "note.remove" : "controller.remove"}].push_back(row->id);
		edit(std::move(changes));
	}

	void ListEditor::openArticulationMenu(const Row& row)
	{
		m_menuRow.emplace(row.part, row.id);
		m_menuNote = row.isNote();
		const Json* map = trackArticulationMap(m_project, row.track);
		const std::string items = m_menuNote ? articulationItems(map, "attribute", row.articulations)
											 : articulationItems(map, "direction", {row.articulation});
		if (Rml::Element* menu = m_menus.back().get(); menu != nullptr && menu->GetInnerRML() != items)
			menu->SetInnerRML(items);
	}

	void ListEditor::chooseArticulation(const std::string& name)
	{
		const Row* row = nullptr;
		for (const Row& each : m_rows)
			if (m_menuRow && each.part == m_menuRow->first && each.id == m_menuRow->second &&
				each.isNote() == m_menuNote)
				row = &each;
		const Json* map = row != nullptr ? trackArticulationMap(m_project, row->track) : nullptr;
		if (map == nullptr)
			return;
		std::map<std::pair<uint64_t, std::string>, Json> changes;
		if (row->isNote())
			changes[{row->part, "note.set"}].push_back(
				{{"id", row->id}, {"articulations", toggleAttribute(*map, row->articulations, name)}});
		else if (name != row->articulation)
			changes[{row->part, "controller.set"}].push_back({{"id", row->id}, {"articulation", name}});
		edit(std::move(changes));
	}

	void ListEditor::click(Rml::Element& target, bool ctrl)
	{
		if (target.HasAttribute("articulation") && target.GetTagName() == "menuitem")
		{
			chooseArticulation(attribute(target, "articulation"));
			return;
		}
		// The toolbar's Nudge section (p. 1246): the points beside the Nudge Settings show its buttons, and the
		// buttons nudge the selected events by a step of the nudge grid.
		if (const Rml::Element* button = buttonOf(&target); button != nullptr)
		{
			if (button->HasAttribute("list-nudge"))
			{
				nudge(attribute(*button, "list-nudge"));
				return;
			}
			if (button->GetId() == "list-nudge-show")
			{
				showNudgeButtons(!m_nudgeButtonsShown);
				return;
			}
			if (button->HasAttribute("setting"))
			{
				const std::string setting = attribute(*button, "setting");
				setView({{setting, !m_view.value(setting, false)}});
				return;
			}
			if (button->GetId() == "list-solo")
			{
				setView({{"soloEditor", !m_view.value("soloEditor", false)}});
				return;
			}
			// The Snap On/Off (p. 1247): the project's snap setting, which the project window's toolbar shows too.
			if (button->GetId() == "list-snap")
			{
				m_binding.send("snap.set", {{"on", !m_snap.on}});
				return;
			}
		}
		// The Nudge Settings menu (pp. 1246, 62, 258, 267): a link takes the other's place, or goes off again and
		// leaves the nudge grid a time format of its own; choosing a format deactivates both links, and a step is
		// that of the format the nudge grid follows.
		if (target.HasAttribute("nudge-link"))
		{
			const bool grid = attribute(target, "nudge-link") == "grid";
			const bool on = grid ? m_nudge.source == engine::NudgeGridSource::SnapGrid
								 : m_nudge.source == engine::NudgeGridSource::PrimaryTimeFormat;
			if (on)
				setNudge({{"linkToGrid", false}, {"linkToPrimaryTimeFormat", false}});
			else if (grid)
				setNudge({{"linkToGrid", true}});
			else
				setNudge({{"linkToPrimaryTimeFormat", true}});
			return;
		}
		if (target.HasAttribute("nudge-format"))
		{
			setNudge({{"linkToGrid", false}, {"linkToPrimaryTimeFormat", false},
				{"format", attribute(target, "nudge-format")}});
			return;
		}
		if (target.HasAttribute("nudge-grid"))
		{
			// The step of the format the nudge grid follows, which leaves the own format as it is. Under Link to
			// Grid, where that step is the snap grid's, the snap grid's own step changes instead (p. 62).
			const std::string step = attribute(target, "nudge-grid");
			const std::string format = engine::gridFormatName(nudgeFormat());
			if (m_nudge.source == engine::NudgeGridSource::SnapGrid)
			{
				m_binding.send("snap.set", {{"grid", step}, {"format", format}});
				return;
			}
			Json grids = Json::object();
			grids[format] = step;
			setNudge({{"grids", std::move(grids)}});
			return;
		}
		if (target.HasAttribute("solo-mode"))
		{
			setView({{"soloEditorMode", attribute(target, "solo-mode")}});
			return;
		}
		// The Snap Type menu (p. 1247).
		if (target.HasAttribute("snap-type"))
		{
			m_binding.send("snap.set", {{"type", attribute(target, "snap-type")}});
			return;
		}
		// Set up Window Layout's items and Show/Hide Value Display, whose click can be on its icon.
		if (const Rml::Element* layout = target.HasAttribute("layout") ? &target : target.GetParentNode();
			layout != nullptr && layout->HasAttribute("layout"))
		{
			const std::string name = attribute(*layout, "layout");
			setView({{name, !m_view.value(name, name != "showStatusLine")}});
			return;
		}
		if (target.HasAttribute("list-format"))
		{
			// The ruler time format menu (pp. 69, 1132): with Ctrl (Cmd), the format is the primary time
			// format too, for all windows.
			const std::string format = attribute(target, "list-format");
			setView({{"timeFormat", format}});
			if (ctrl)
				m_binding.send("project.setTimeFormat", {{"timeFormat", format}});
			return;
		}
		if (target.HasAttribute("list-tool"))
		{
			m_tool = attribute(target, "list-tool");
		}
		else if (target.HasAttribute("insert-type"))
		{
			m_insertType = attribute(target, "insert-type");
		}
		else if (target.HasAttribute("focus"))
		{
			m_focus = attribute(target, "focus");
			m_focusPreset.clear();
			m_presetEvents.clear();
		}
		else if (target.HasAttribute("focus-preset"))
		{
			// A user preset of the rule editor, applied as the filter: only the events its filters find show
			// (p. 1250).
			m_focus = "none";
			m_focusPreset = attribute(target, "focus-preset");
			m_presetEvents.clear();
			findPresetEvents();
		}
		else if (target.HasAttribute("focus-setup"))
		{
			// The rule editor for the notes selected here or the parts edited, as MIDI > Rule Editor opens it.
			runCommand("midi.ruleEditor");
			return;
		}
		else if (target.HasAttribute("length"))
		{
			setView({{"lengthQuantize", attribute(target, "length")}});
			return;
		}
		else if (target.HasAttribute("event-colors"))
		{
			setView({{"eventColors", attribute(target, "event-colors")}});
			return;
		}
		else if (target.HasAttribute("event-colors-setup"))
		{
			if (!target.HasAttribute("disabled"))
				openColorsSetup();
			return;
		}
		else if (target.HasAttribute("event-type"))
		{
			// A click hides or shows the type; with Ctrl (Cmd) it shows that type alone, and again all (p. 1254).
			const std::string type = attribute(target, "event-type");
			if (ctrl)
			{
				std::set<std::string> others;
				for (const auto& [each, label] : g_types)
					if (type != each)
						others.insert(each);
				m_hidden = m_hidden == others ? std::set<std::string>() : others;
			}
			else if (m_hidden.erase(type) == 0)
			{
				m_hidden.insert(type);
			}
		}
		else
		{
			return;
		}
		render();
	}

	void ListEditor::eventColors(const Json& part, const Json& track, const Json* map, size_t first,
		const std::vector<std::pair<int64_t, const Json*>>& chords)
	{
		const std::string colors = m_view.value("eventColors", std::string("velocity"));
		if (colors == "part")
		{
			const Json own = part.value("color", Json());
			const Json color = own.is_string() ? own : track.value("color", Json());
			for (size_t i = first; i < m_rows.size() && color.is_string(); ++i)
				m_rows[i].color = color.get<std::string>();
			return;
		}
		if (colors == "soundSlot")
		{
			if (map == nullptr)
				return;
			const Json& slots = map->at("slots");
			const auto played = engine::midi::soundSlots(*map, part);
			for (size_t i = first; i < m_rows.size(); ++i)
				if (const auto slot = played.find(m_rows[i].id);
					m_rows[i].isNote() && slot != played.end() && slot->second < slots.size())
					m_rows[i].color = slots.at(slot->second).value("color", std::string());
			return;
		}
		if (!m_schemeColors.is_object())
			return;
		const auto scheme = m_schemeColors.find(colors);
		if (scheme == m_schemeColors.end())
			return;
		const int64_t gridTicks = colors == "gridMatch" ? grid() : 0;
		for (size_t i = first; i < m_rows.size(); ++i)
		{
			Row& row = m_rows[i];
			std::optional<size_t> index;
			if (colors == "channel" && hasChannel(row.type))
			{
				index = static_cast<size_t>(row.channel);
			}
			else if (colors == "velocity" && row.isNote())
			{
				index = static_cast<size_t>(std::lround(row.value * g_maxVelocity)) / 16;
			}
			else if (colors == "pitch" && row.isNote())
			{
				index = static_cast<size_t>(row.number) % 12;
			}
			else if (colors == "gridMatch" && gridTicks > 0 && scheme->size() >= 2)
			{
				// On the grid, the color of the cell within its bar; off it, the palette's last color (p. 1133).
				const auto cell = gridMatchCell(row.start, gridTicks, m_time, static_cast<int64_t>(scheme->size()) - 1);
				index = cell.has_value() ? static_cast<size_t>(*cell) : static_cast<size_t>(scheme->size() - 1);
			}
			else if (colors == "voice" && row.isNote())
			{
				if (row.voice < 0)
					continue; // no voice assigned: the style sheets' color
				index = static_cast<size_t>(row.voice);
			}
			else if (colors == "scaleChords" && row.isNote())
			{
				index = scaleChordsIndex(row.number, row.start, chords);
			}
			if (index.has_value() && *index < scheme->size())
				row.color = scheme->at(*index).get<std::string>();
		}
	}

	void ListEditor::openColorsSetup()
	{
		openDialog("event-colors.rml", {{"scheme", m_view.value("eventColors", std::string("velocity"))}});
	}

	void ListEditor::showFocusPresets()
	{
		const Rml::Element* root = m_root.get();
		Rml::Element* menu = root != nullptr && root->GetOwnerDocument() != nullptr
			? root->GetOwnerDocument()->GetElementById("list-focus-presets-menu")
			: nullptr;
		if (menu == nullptr)
			return;
		std::string items;
		for (const Json& preset : m_presets)
			if (!preset.value("factory", false))
			{
				const std::string name = Rml::StringUtilities::EncodeRml(preset.value("name", std::string()));
				items.append(R"(<menuitem type="toggle" focus-preset=")")
					.append(name)
					.append(R"(">)")
					.append(name)
					.append("</menuitem>");
			}
		if (menu->GetInnerRML() != items)
			menu->SetInnerRML(items);
	}

	void ListEditor::findPresetEvents()
	{
		if (m_focusPreset.empty() || !m_view.contains("parts"))
			return;
		const std::string preset = m_focusPreset;
		m_binding.send("midi.findByRules", {{"parts", m_view.at("parts")}, {"preset", preset}},
			[this, alive = std::weak_ptr<bool>(m_alive), preset](const engine::Result& result)
			{
				if (alive.expired() || !result.ok() || preset != m_focusPreset)
					return;
				std::set<uint64_t> found;
				for (const Json& id : result.value.at("notes"))
					found.insert(id.get<uint64_t>());
				for (const Json& id : result.value.at("controllers"))
					found.insert(id.get<uint64_t>());
				if (found != m_presetEvents)
				{
					m_presetEvents = std::move(found);
					render();
				}
			});
	}

	void ListEditor::openSysexEditor(const Row& row)
	{
		if (Rml::ElementDocument* dialog = openDialog("sysex-editor.rml",
				{{"part", std::to_string(row.part)}, {"controller", std::to_string(row.id)}, {"data", hex(row.data)}}))
			m_sysexEditor = dialog->GetObserverPtr();
	}

	Rml::ElementDocument* ListEditor::openDialog(
		const std::string& name, const std::vector<std::pair<std::string, std::string>>& attributes)
	{
		const Rml::Element* root = m_root.get();
		if (root == nullptr || root->GetContext() == nullptr)
			return nullptr;
		const std::string path =
			std::filesystem::u8path(root->GetOwnerDocument()->GetSourceURL()).replace_filename(name).generic_u8string();
		Rml::ElementDocument* dialog = root->GetContext()->LoadDocument(path);
		if (dialog == nullptr)
		{
			logging::warning("The list editor can't open the dialog {}", path);
			return nullptr;
		}
		for (const auto& [attribute, value] : attributes)
			dialog->SetAttribute(attribute, value);
		dialog->Show(Rml::ModalFlag::Modal);
		return dialog;
	}

	void ListEditor::ProcessEvent(Rml::Event& event)
	{
		Rml::Element* target = event.GetTargetElement();
		if (target == nullptr || m_view.empty())
			return;
		const bool ctrl = event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0;
		switch (event.GetId())
		{
		case Rml::EventId::Keydown:
		{
			m_ctrl = ctrl;
			// While anything in the editor has the focus, also a toolbar button, and no value is typed, Delete and
			// Backspace delete the selected events (pp. 1255, 1258) instead of the key commands.
			const auto key = static_cast<Rml::Input::KeyIdentifier>(event.GetParameter<int>("key_identifier", 0));
			if (target->GetTagName() != "input" && !ctrl && event.GetParameter("alt_key", 0) == 0 &&
				(key == Rml::Input::KI_DELETE || key == Rml::Input::KI_BACK))
			{
				eraseSelected();
				event.StopPropagation();
			}
			showPointer(event); // a modifier key may change what a press there does
			break;
		}
		case Rml::EventId::Keyup:
			showPointer(event);
			break;
		case Rml::EventId::Mousedown:
			m_doubleClicked = false;
			if (event.GetParameter("button", 0) == 1 && event.GetCurrentElement() == m_root.get())
			{
				// After the document's popup behavior opened the menu (capture phase): the open menu moves inside the
				// window again for the items filled in here. The press can be on the cell's text.
				const Rml::Element* cell = target->HasAttribute("contextmenu") ? target : target->GetParentNode();
				if (const Row* row = rowOf(target);
					row != nullptr && cell != nullptr && cell->HasAttribute("contextmenu"))
					openArticulationMenu(*row);
				break;
			}
			if (event.GetParameter("button", 0) != 0)
				break;
			// A click on the Attributes column opens its menu too (p. 1291), under the cell: the popup behavior opens
			// it on the click, the items are filled in here.
			if (const Row* row = rowOf(target); row != nullptr && event.GetCurrentElement() == m_root.get())
				if (const Rml::Element* cell = target->HasAttribute("menu") ? target : target->GetParentNode();
					cell != nullptr && cell->HasAttribute("menu"))
					openArticulationMenu(*row);
			if (event.GetCurrentElement() == m_listened.get())
			{
				// A left press anywhere in the window while a gesture goes on, also in another document such as a
				// floating panel (#864): the gesture's mouseup never came, as when the mouse went up outside the
				// window. It ends without its effect before anything hears the press. Only the bars change, so
				// render() keeps the rows' elements, the press's target among them.
				if (cancel())
					render();
				break;
			}
			press(event);
			break;
		case Rml::EventId::Mousemove:
			m_mouseX = event.GetParameter("mouse_x", 0.0F);
			showMouse(event);
			showPointer(event);
			drag(event);
			break;
		case Rml::EventId::Mouseup:
			if (event.GetParameter("button", 0) == 0)
				release(event);
			break;
		case Rml::EventId::Drag:
			m_dragged = true;
			// The ruler is a drag element: past the list editor only it hears the mouse.
			if (m_gesture == Gesture::Zoom)
				drag(event);
			break;
		case Rml::EventId::Mousescroll:
			wheel(event);
			break;
		case Rml::EventId::Dragend:
			// After the mouseup, if there was one: a gesture that it ended is over.
			if (m_gesture != Gesture::None)
				release(event);
			break;
		case Rml::EventId::Mouseout:
			// The mouse left the window during a gesture whose drag never started, as when the window lost the focus
			// before the mouse moved (#1191): no dragend comes, so it ends here without its effect (#1756).
			if (target == m_keyDocument.get() && !m_dragged && cancel())
				render();
			break;
		case Rml::EventId::Click:
			// A click in the auditioning column moves the cursor to the event's start, a double click also starts or
			// stops playback (p. 1251). The click that ends a double click comes after its dblclick, and doesn't locate
			// again: playback that it started would jump back to the event.
			if (const Row* row = rowOf(target);
				row != nullptr && closest(target, "list-audition", m_root.get()) != nullptr)
			{
				if (!std::exchange(m_doubleClicked, false))
					m_binding.send("transport.locate",
						{{"position", std::max<int64_t>(0, m_time.tempo.toSamples(row->start, m_time.sampleRate))}});
			}
			else
			{
				click(*target, ctrl);
				// A click on a SysEx event's Attributes column opens the MIDI SysEx Editor (p. 1258); the press has
				// selected the event. The click can be on the cell's text.
				const Rml::Element* cell = target->HasAttribute("field") ? target : target->GetParentNode();
				if (row != nullptr && row->editable && row->type == "sysEx" && cell != nullptr &&
					attribute(*cell, "field") == "attributes")
					openSysexEditor(*row);
			}
			showPointer(event); // a click that switched the tool changed what a press there does
			break;
		case Rml::EventId::Dblclick:
			if (rowOf(target) != nullptr && closest(target, "list-audition", m_root.get()) != nullptr)
			{
				m_binding.send("transport.toggle");
				m_doubleClicked = true;
				break;
			}
			// A double click with the zoom tool undoes the last zoom before it, and with Alt (Opt) redoes the last one
			// undone (p. 104). Its own clicks leave the zoom history and the stretch as they found them: the first
			// click's zoom goes and the second zooms nothing.
			if (m_tool == "zoom" && closest(target, "list-event-lane", m_root.get()) != nullptr)
			{
				m_gesture = Gesture::None;
				if (Rml::Element* rect = m_rectangle.get())
					rect->SetClass("shown", false);
				m_zoomUndo.resize(std::min(m_zoomUndo.size(), m_clickUndo));
				m_zoomRedo = m_clickRedo;
				showRange(static_cast<double>(m_clickView.first), 0.0, static_cast<double>(m_clickView.second));
				zoom(event.GetParameter("alt_key", 0) != 0 ? "redo" : "undo");
			}
			break;
		case Rml::EventId::Change:
			if (target->HasAttribute("loop-field"))
			{
				if (std::optional<Json> loop = typedTrackLoop(attribute(*target, "loop-field"),
						event.GetParameter<Rml::String>("value", ""), m_view, m_project, m_time))
					setView(std::move(*loop));
				break;
			}
			if (target->GetId() == "list-insert-velocity")
				setView({{"insertVelocity",
					std::clamp(event.GetParameter<float>("value", 100.0F) / g_maxVelocity, 0.0, 1.0)}});
			else if (const Row* row = rowOf(target); row != nullptr && target->HasAttribute("field"))
				editField(*row, attribute(*target, "field"), event.GetParameter<Rml::String>("value", ""));
			break;
		default:
			break;
		}
	}

	void ListEditor::press(Rml::Event& event)
	{
		// The window's mousedown in the capture phase (ProcessEvent) has ended a gesture whose end never came.
		m_dragged = false;
		begin(event);
		if (m_gesture == Gesture::None)
			return;
		listen(true);
		dragBody(true);
	}

	bool ListEditor::cancel()
	{
		listen(false);
		dragBody(false);
		m_gesture = Gesture::None;
		if (Rml::Element* rect = m_rectangle.get())
			rect->SetClass("shown", false);
		if (Rml::Element* line = m_trimLine.get())
			line->SetClass("shown", false);
		const bool shown = !m_values.empty();
		m_values.clear();
		return shown;
	}

	void ListEditor::listen(bool on)
	{
		if (Rml::Element* listened = m_listened.get())
		{
			listened->RemoveEventListener(Rml::EventId::Mouseup, this);
			listened->RemoveEventListener(Rml::EventId::Mouseout, this);
			listened->RemoveEventListener(Rml::EventId::Mousedown, this, true);
		}
		m_listened.reset();
		// The context's root element, the parent of its documents, hears them in every document of the window: a drag
		// released over a floating panel ends there, and a press there ends one whose mouseup never came (#864).
		if (const Rml::Element* root = m_root.get(); on && root != nullptr)
			if (Rml::Context* context = root->GetContext(); context != nullptr && context->GetRootElement() != nullptr)
			{
				Rml::Element* top = context->GetRootElement();
				top->AddEventListener(Rml::EventId::Mouseup, this);
				top->AddEventListener(Rml::EventId::Mouseout, this);
				// In the capture phase: before the press reaches the root or anything else in the window.
				top->AddEventListener(Rml::EventId::Mousedown, this, true);
				m_listened = top->GetObserverPtr();
			}
	}

	void ListEditor::dragBody(bool on)
	{
		Rml::Element* root = m_root.get();
		Rml::Element* body = root == nullptr ? nullptr : root->QuerySelector(".list-editor-body");
		if (body == nullptr)
			return;
		body->SetClass("in-gesture", on);
		// RmlUi looks for the drag element right after a press's mousedown, from the computed values: the press that
		// starts a gesture needs them with the class, the press that ends a lost one, or comes in the same frame as a
		// mouseup, without it.
		if (Rml::ElementDocument* owner = root->GetOwnerDocument())
			owner->UpdateDocument();
	}

	void ListEditor::begin(Rml::Event& event)
	{
		m_gesture = Gesture::None;
		const Rml::Element* root = m_root.get();
		Rml::Element* target = event.GetTargetElement();
		if (Rml::Element* ruler = closest(target, "list-ruler", root))
		{
			// While the independent track loop is on, Ctrl (Cmd) and a click set its start, Alt (Opt) and a click its
			// end (p. 1142).
			const bool setsStart = event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0;
			if (m_view.value("trackLoop", false) && (setsStart || event.GetParameter("alt_key", 0) != 0))
			{
				const double at = ticksAt(event, ruler->GetAbsoluteOffset(Rml::BoxArea::Border).x,
					std::max(ruler->GetBox().GetSize(Rml::BoxArea::Border).x, 1.0F));
				setView({{setsStart ? "trackLoopStart" : "trackLoopEnd", std::max<int64_t>(0, snap(at))}});
				return;
			}
			// A drag down in the ruler's lower half zooms in, up zooms out, around where it started, which stays under
			// the mouse as it goes across (#719, p. 101). The upper half is for the locators.
			if (event.GetParameter("mouse_y", 0.0F) < ruler->GetAbsoluteOffset(Rml::BoxArea::Border).y +
					(ruler->GetBox().GetSize(Rml::BoxArea::Border).y / 2.0F))
				return;
			m_gesture = Gesture::Zoom;
			m_laneLeft = ruler->GetAbsoluteOffset(Rml::BoxArea::Border).x;
			m_laneWidth = std::max(ruler->GetBox().GetSize(Rml::BoxArea::Border).x, 1.0F);
			m_pressedAt = ticksAt(event, m_laneLeft, m_laneWidth);
			m_pressY = event.GetParameter("mouse_y", 0.0F);
			m_zoomLength = m_zoom.length();
			m_zoomBefore = {m_zoom.from(), m_zoom.length()};
			return;
		}
		if (closest(target, "list-editor-body", root) == nullptr || closest(target, "list-audition", root) != nullptr)
			return;
		const bool modified = event.GetParameter("shift_key", 0) != 0 || event.GetParameter("ctrl_key", 0) != 0 ||
			event.GetParameter("meta_key", 0) != 0;
		const Row* row = rowOf(target);
		if (row != nullptr && !row->editable)
			row = nullptr;
		m_pressed.reset();
		if (row != nullptr)
			m_pressed = *row;
		Rml::Element* lane = closest(target, "list-event-lane", root);
		if (m_tool == "zoom" && lane != nullptr)
		{
			// The zoom tool: a click zooms in by 2 around it, with Alt (Opt) out, and a drag across the event display
			// zooms the stretch it spans, in one step of the zoom history (p. 101).
			m_gesture = Gesture::ZoomBox;
			m_laneLeft = lane->GetAbsoluteOffset(Rml::BoxArea::Border).x;
			m_laneWidth = std::max(lane->GetBox().GetSize(Rml::BoxArea::Border).x, 1.0F);
			m_pressedAt = ticksAt(event, m_laneLeft, m_laneWidth);
			m_pressX = event.GetParameter("mouse_x", 0.0F);
			m_pressY = event.GetParameter("mouse_y", 0.0F);
			m_pressAlt = event.GetParameter("alt_key", 0) != 0;
			return;
		}
		if (m_tool == "draw")
		{
			// Draws in the event display: a click a note of the length quantize's length, a drag a multiple of it.
			if (lane != nullptr)
			{
				const double at = ticksAt(event, *lane);
				m_pressedAt = static_cast<double>(snap(at - (static_cast<double>(snapStep(at)) / 2.0)));
				m_gesture = Gesture::Draw;
			}
			return;
		}
		if ((m_tool == "objectSelection" || m_tool == "mute") && lane != nullptr &&
			closest(target, "list-event", root) == nullptr)
		{
			// A press in the event display off the events starts the selection rectangle (p. 1255). A release
			// without a drag does what the press did before: the empty rest deselects, a row's empty lane selects
			// its event, with Ctrl (Cmd) or Shift toggling it. The mute tool's rectangle mutes instead.
			m_gesture = Gesture::Select;
			m_laneLeft = lane->GetAbsoluteOffset(Rml::BoxArea::Border).x;
			m_laneWidth = std::max(lane->GetBox().GetSize(Rml::BoxArea::Border).x, 1.0F);
			m_pressedAt = ticksAt(event, m_laneLeft, m_laneWidth);
			m_pressX = event.GetParameter("mouse_x", 0.0F);
			m_pressY = event.GetParameter("mouse_y", 0.0F);
			m_pressCtrl = event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0;
			m_pressShift = event.GetParameter("shift_key", 0) != 0;
			m_pressFiller = closest(target, "list-filler", root) != nullptr;
			return;
		}
		if (m_tool == "trim" && lane != nullptr)
		{
			// The trim tool works in the event display (pp. 1215, 1245): a press on a note's bar or off the events
			// starts its line. A click without a drag trims the pressed note at the press, a drag the notes whose
			// rows the line spans.
			m_gesture = Gesture::Trim;
			m_laneLeft = lane->GetAbsoluteOffset(Rml::BoxArea::Border).x;
			m_laneWidth = std::max(lane->GetBox().GetSize(Rml::BoxArea::Border).x, 1.0F);
			m_pressedAt = ticksAt(event, m_laneLeft, m_laneWidth);
			m_pressX = event.GetParameter("mouse_x", 0.0F);
			m_pressY = event.GetParameter("mouse_y", 0.0F);
			return;
		}
		if (row == nullptr)
		{
			if (closest(target, "list-filler", root) != nullptr && !modified)
				select({});
			return;
		}
		if (m_tool == "erase")
		{
			erase(*row);
			return;
		}
		if (m_tool == "mute")
		{
			// A click on an event mutes or unmutes it (p. 1255); the mute tool works in the event display only.
			if (closest(target, "list-event", root) != nullptr)
				toggleMute({row->key()});
			return;
		}
		if (const Rml::Element* values = closest(target, "list-value-lane", root); values != nullptr && bar(*row))
		{
			// A drag in the value display sets each event's value it crosses (p. 1255).
			m_gesture = Gesture::Values;
			m_values.clear();
			drag(event);
			return;
		}
		if (modified)
		{
			std::set<std::pair<uint64_t, uint64_t>> rows = m_selection;
			if (rows.erase(row->key()) == 0)
				rows.insert(row->key());
			select(std::move(rows));
			return;
		}
		// Decides the move before selecting: select() renders, and a Focus filter can then rebuild the rows, which
		// destroys target and lane.
		if (Rml::Element* shown = closest(target, "list-event", root); lane != nullptr && shown != nullptr)
		{
			// At a note's end the drag resizes it (p. 1255): within g_edge of it, on a note at least three times as
			// wide.
			const float ratio =
				root->GetContext() != nullptr ? root->GetContext()->GetDensityIndependentPixelRatio() : 1.0F;
			const float width = shown->GetBox().GetSize(Rml::BoxArea::Border).x;
			const float x = event.GetParameter("mouse_x", 0.0F) - shown->GetAbsoluteOffset(Rml::BoxArea::Border).x;
			const bool end = row->isNote() && width > 3 * g_edge * ratio && x >= width - (g_edge * ratio);
			m_gesture = end ? Gesture::Resize : Gesture::Move;
			m_copy = !end && event.GetParameter("alt_key", 0) != 0;
			m_laneLeft = lane->GetAbsoluteOffset(Rml::BoxArea::Border).x;
			m_laneWidth = std::max(lane->GetBox().GetSize(Rml::BoxArea::Border).x, 1.0F);
			m_pressedAt = ticksAt(event, m_laneLeft, m_laneWidth);
		}
		// With a Focus filter a move's or a resize's rows wait for editor.changed: rebuilt under the press, they would
		// take the pressed element from under the mouse, and RmlUi would start no drag, so no dragend past the window's
		// edge.
		if (!selected(*row))
			select({row->key()}, (m_gesture != Gesture::Move && m_gesture != Gesture::Resize) || m_focus == "none");
	}

	void ListEditor::drag(Rml::Event& event)
	{
		if (m_gesture == Gesture::Zoom)
		{
			const Rml::Context* context = m_root ? m_root->GetContext() : nullptr;
			const float ratio = context != nullptr ? context->GetDensityIndependentPixelRatio() : 1.0F;
			const double down = (event.GetParameter("mouse_y", 0.0F) - m_pressY) / ratio;
			const double length =
				static_cast<double>(m_zoomLength) * std::pow(2.0, -down / TimelineZoom<int64_t>::g_zoomDrag);
			const double fraction = (event.GetParameter("mouse_x", 0.0F) - m_laneLeft) / m_laneWidth;
			showRange(m_pressedAt, fraction, length);
			return;
		}
		if (m_gesture == Gesture::Select)
		{
			dragSelect(event);
			return;
		}
		if (m_gesture == Gesture::ZoomBox)
		{
			dragZoomBox(event);
			return;
		}
		if (m_gesture == Gesture::Trim)
		{
			dragTrim(event);
			return;
		}
		if (m_gesture != Gesture::Values)
			return;
		Rml::Element* target = event.GetTargetElement();
		const Row* row = rowOf(target);
		Rml::Element* lane = closest(target, "list-value-lane", m_root.get());
		if (row == nullptr || lane == nullptr || !row->editable || !bar(*row))
			return;
		const Rml::Vector2f origin = lane->GetAbsoluteOffset(Rml::BoxArea::Border);
		const float width = std::max(lane->GetBox().GetSize(Rml::BoxArea::Border).x, 1.0F);
		const float value = std::clamp((event.GetParameter("mouse_x", 0.0F) - origin.x) / width, 0.0F, 1.0F);
		m_values[row->key()] = value;
		// Only the bar changes: rebuilding the list on every mouse move costs what all its rows do.
		if (Rml::Element* shown = lane->QuerySelector(".list-value"))
			shown->SetProperty(Rml::PropertyId::Width, percent(value * 100.0));
	}

	// The selection rectangle while it is dragged (p. 1255): .tool-rectangle where the press and the mouse are in
	// the rows, over the event display's part of their width.
	void ListEditor::dragSelect(Rml::Event& event)
	{
		Rml::Element* root = m_root.get();
		Rml::Element* rows = root != nullptr ? root->QuerySelector(".list-editor-rows") : nullptr;
		if (rows == nullptr)
			return;
		const float ratio =
			root->GetContext() != nullptr ? root->GetContext()->GetDensityIndependentPixelRatio() : 1.0F;
		const Rml::Vector2f offset = rows->GetAbsoluteOffset(Rml::BoxArea::Border);
		const float laneLeft = (m_laneLeft - offset.x) / ratio;
		const float laneWidth = m_laneWidth / ratio;
		const float x0 = std::clamp((m_pressX - offset.x) / ratio, laneLeft, laneLeft + laneWidth);
		const float x1 =
			std::clamp((event.GetParameter("mouse_x", 0.0F) - offset.x) / ratio, laneLeft, laneLeft + laneWidth);
		const float y0 = (m_pressY - offset.y) / ratio;
		const float y1 = (event.GetParameter("mouse_y", 0.0F) - offset.y) / ratio;
		showRectangle(*rows, std::min(x0, x1), std::min(y0, y1), std::abs(x1 - x0), std::abs(y1 - y0));
	}

	// The zoom tool's rectangle while it is dragged across the event display (p. 101), as the selection rectangle's:
	// over the rows' event display, from the press to the mouse.
	void ListEditor::dragZoomBox(Rml::Event& event)
	{
		Rml::Element* root = m_root.get();
		Rml::Element* rows = root != nullptr ? root->QuerySelector(".list-editor-rows") : nullptr;
		if (rows == nullptr)
			return;
		const float ratio =
			root->GetContext() != nullptr ? root->GetContext()->GetDensityIndependentPixelRatio() : 1.0F;
		const Rml::Vector2f offset = rows->GetAbsoluteOffset(Rml::BoxArea::Border);
		const float laneLeft = (m_laneLeft - offset.x) / ratio;
		const float laneWidth = m_laneWidth / ratio;
		const float x0 = std::clamp((m_pressX - offset.x) / ratio, laneLeft, laneLeft + laneWidth);
		const float x1 =
			std::clamp((event.GetParameter("mouse_x", 0.0F) - offset.x) / ratio, laneLeft, laneLeft + laneWidth);
		const float y0 = (m_pressY - offset.y) / ratio;
		const float y1 = (event.GetParameter("mouse_y", 0.0F) - offset.y) / ratio;
		showRectangle(*rows, std::min(x0, x1), std::min(y0, y1), std::abs(x1 - x0), std::abs(y1 - y0));
	}

	// The .tool-rectangle in the rows, in dp from their top left corner, .shown while it is dragged.
	void ListEditor::showRectangle(Rml::Element& rows, float left, float top, float width, float height)
	{
		if (const Rml::Element* rect = m_rectangle.get(); rect == nullptr || rect->GetParentNode() == nullptr)
		{
			// render() rebuilds the rows' elements when the events change: the rectangle went with them, and comes
			// back here.
			Rml::ElementPtr made = rows.GetOwnerDocument()->CreateElement("div");
			made->SetClassNames("tool-rectangle");
			m_rectangle = rows.AppendChild(std::move(made))->GetObserverPtr();
		}
		Rml::Element* rect = m_rectangle.get();
		rect->SetClass("shown", true);
		rect->SetProperty(Rml::PropertyId::Left, dp(left));
		rect->SetProperty(Rml::PropertyId::Top, dp(top));
		rect->SetProperty(Rml::PropertyId::Width, dp(width));
		rect->SetProperty(Rml::PropertyId::Height, dp(height));
	}

	// The trim tool's line from the press to the mouse while it is dragged (p. 1215), with Ctrl (Cmd) vertical at the
	// press: .list-editor-trim-line in the rows, as long as the drag, turned towards the mouse.
	void ListEditor::dragTrim(Rml::Event& event)
	{
		Rml::Element* root = m_root.get();
		Rml::Element* rows = root != nullptr ? root->QuerySelector(".list-editor-rows") : nullptr;
		if (rows == nullptr)
			return;
		if (const Rml::Element* line = m_trimLine.get(); line == nullptr || line->GetParentNode() == nullptr)
		{
			// render() rebuilds the rows' elements when the events change: the line went with them, and comes back
			// here.
			Rml::ElementPtr made = rows->GetOwnerDocument()->CreateElement("div");
			made->SetClassNames("list-editor-trim-line");
			m_trimLine = rows->AppendChild(std::move(made))->GetObserverPtr();
		}
		Rml::Element* line = m_trimLine.get();
		const float ratio =
			root->GetContext() != nullptr ? root->GetContext()->GetDensityIndependentPixelRatio() : 1.0F;
		const Rml::Vector2f offset = rows->GetAbsoluteOffset(Rml::BoxArea::Border);
		const bool vertical = event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0;
		const float dx = vertical ? 0.0F : (event.GetParameter("mouse_x", 0.0F) - m_pressX) / ratio;
		const float dy = (event.GetParameter("mouse_y", 0.0F) - m_pressY) / ratio;
		line->SetClass("shown", true);
		line->SetProperty(Rml::PropertyId::Left, dp((m_pressX - offset.x) / ratio));
		line->SetProperty(Rml::PropertyId::Top, dp((m_pressY - offset.y) / ratio));
		line->SetProperty(Rml::PropertyId::Width, dp(std::hypot(dx, dy)));
		line->SetProperty("transform", "rotate(" + std::to_string(std::atan2(dy, dx)) + "rad)");
	}

	// The trim tool's release (p. 1215): a click without a drag cuts off the pressed note's end at the press, with
	// Alt (Opt) its start up to it; a drag cuts each note whose row the line from the press to the release spans
	// where the line passes the row's middle, within one row at the release, with Ctrl (Cmd) the vertical line at
	// the press. The notes of several parts go in one undo step.
	void ListEditor::trim(const Rml::Event& event)
	{
		if (Rml::Element* line = m_trimLine.get())
			line->SetClass("shown", false);
		const bool alt = event.GetParameter("alt_key", 0) != 0;
		std::map<std::pair<uint64_t, std::string>, Json> changes;
		const auto cut = [&](const Row& row, double at)
		{
			if (!row.editable || !row.isNote())
				return;
			const int64_t where = std::llround(at);
			if (where <= row.start || where >= row.start + row.length)
				return;
			Json change = {{"id", row.id}};
			if (alt)
			{
				change["position"] = std::max<int64_t>(where - row.partStart, 0);
				change["length"] = row.start + row.length - where;
			}
			else
			{
				change["length"] = where - row.start;
			}
			changes[{row.part, "note.set"}].push_back(std::move(change));
		};
		if (!m_dragged)
		{
			if (m_pressed)
			{
				// The rows may have changed since the press (an undo, for example): cut the row as it is now.
				const Row* row = &*m_pressed;
				for (const Row& current : m_rows)
					if (current.part == m_pressed->part && current.id == m_pressed->id &&
						current.isNote() == m_pressed->isNote())
					{
						row = &current;
						break;
					}
				cut(*row, m_pressedAt);
			}
		}
		else if (Rml::Element* root = m_root.get(); root != nullptr)
		{
			if (Rml::Element* rows = root->QuerySelector(".list-editor-rows"); rows != nullptr)
			{
				// The rows among the children: the trim line itself is one of them while it is dragged.
				std::vector<int> rowIndices;
				for (int i = 0; i < rows->GetNumChildren(); ++i)
					if (rows->GetChild(i)->IsClassSet("list-row"))
						rowIndices.push_back(i);
				const int count = static_cast<int>(rowIndices.size());
				if (count > 0)
				{
					const Rml::Vector2f origin = rows->GetAbsoluteOffset(Rml::BoxArea::Border);
					const float high = std::max(rows->GetBox().GetSize(Rml::BoxArea::Border).y, 1.0F);
					const auto shown = static_cast<float>(count);
					const float from = (m_pressY - origin.y) / high * shown;
					const float to = (event.GetParameter("mouse_y", 0.0F) - origin.y) / high * shown;
					const bool vertical =
						event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0;
					const float endX = vertical ? m_pressX : event.GetParameter("mouse_x", 0.0F);
					const int first = std::clamp(static_cast<int>(std::floor(std::min(from, to))), 0, count - 1);
					const int last = std::clamp(static_cast<int>(std::floor(std::max(from, to))), 0, count - 1);
					for (int i = first; i <= last; ++i)
					{
						Rml::Element* element = rows->GetChild(rowIndices[static_cast<size_t>(i)]);
						const Row* row = rowOf(element);
						if (row == nullptr)
							continue;
						const float along = first == last
							? 1.0F
							: std::clamp((static_cast<float>(i) + 0.5F - from) / (to - from), 0.0F, 1.0F);
						cut(*row, ticksAt(m_pressX + (along * (endX - m_pressX)), m_laneLeft, m_laneWidth));
					}
				}
			}
		}
		edit(std::move(changes));
	}

	// The selection rectangle's release (p. 1255): a drag selects the events it encloses, a click without one what a
	// press in the event display off the events does. With the mute tool a drag toggles the mute of the enclosed
	// events, and a click without one that of the row's event.
	void ListEditor::releaseSelect(Rml::Event& event)
	{
		if (Rml::Element* rect = m_rectangle.get())
			rect->SetClass("shown", false);
		if (!m_dragged)
		{
			if (m_tool == "mute")
			{
				if (m_pressed)
					toggleMute({m_pressed->key()});
			}
			else if (m_pressed)
			{
				const Row& row = *m_pressed;
				if (m_pressCtrl || m_pressShift)
				{
					std::set<std::pair<uint64_t, uint64_t>> rows = m_selection;
					if (rows.erase(row.key()) == 0)
						rows.insert(row.key());
					select(std::move(rows));
				}
				else if (!selected(row))
				{
					select({row.key()});
				}
			}
			else if (m_pressFiller && !m_pressCtrl && !m_pressShift)
			{
				select({});
			}
			return;
		}
		// The rows' elements are the events shown, in playback order: an event is enclosed when its row lies within
		// the rectangle's height and its place in the event display within its width, a note with any part of its
		// bar.
		Rml::Element* root = m_root.get();
		const Rml::Element* rows = root != nullptr ? root->QuerySelector(".list-editor-rows") : nullptr;
		if (rows == nullptr)
			return;
		const double at = ticksAt(event, m_laneLeft, m_laneWidth);
		const double x0 = std::min(m_pressedAt, at);
		const double x1 = std::max(m_pressedAt, at);
		const float y0 = std::min(m_pressY, event.GetParameter("mouse_y", 0.0F));
		const float y1 = std::max(m_pressY, event.GetParameter("mouse_y", 0.0F));
		std::set<std::pair<uint64_t, uint64_t>> enclosed;
		for (int i = 0; i < rows->GetNumChildren(); ++i)
		{
			Rml::Element* element = rows->GetChild(i);
			const Row* row = rowOf(element);
			if (row == nullptr || !row->editable)
				continue;
			const Rml::Vector2f top = element->GetAbsoluteOffset(Rml::BoxArea::Border);
			const float height = element->GetBox().GetSize(Rml::BoxArea::Border).y;
			if (top.y + height < y0 || top.y > y1)
				continue;
			const auto start = static_cast<double>(row->start);
			const bool inside = row->isNote() ? (start < x1 && start + static_cast<double>(row->length) > x0)
											  : (start >= x0 && start <= x1);
			if (inside)
			{
				enclosed.insert(row->key());
			}
		}
		if (m_tool == "mute")
		{
			toggleMute(enclosed);
			return;
		}
		std::set<std::pair<uint64_t, uint64_t>> selection;
		if (m_pressCtrl) // Ctrl (Cmd) with the rectangle: the enclosed events toggle within the selection
		{
			selection = m_selection;
			for (const auto& key : enclosed)
				if (selection.erase(key) == 0)
					selection.insert(key);
		}
		else if (m_pressShift) // Shift with it: the enclosed events join the selection
		{
			selection = m_selection;
			selection.insert(enclosed.begin(), enclosed.end());
		}
		else
		{
			selection = std::move(enclosed);
		}
		select(std::move(selection));
	}

	void ListEditor::release(Rml::Event& event)
	{
		listen(false);
		dragBody(false);
		const Gesture gesture = std::exchange(m_gesture, Gesture::None);
		// A press and release without a drag only selects: snapped where it was, an event off the grid would move or
		// copy to the nearest grid line, a note's end there.
		if ((gesture == Gesture::Resize || gesture == Gesture::Move) && !m_dragged)
			return;
		const Rml::Element* root = m_root.get();
		if (gesture == Gesture::Draw)
		{
			int64_t length = lengthQuantize();
			if (Rml::Element* lane = closest(event.GetTargetElement(), "list-event-lane", root))
				length *= std::max<int64_t>(1,
					static_cast<int64_t>(
						std::ceil((ticksAt(event, *lane) - m_pressedAt) / static_cast<double>(length))));
			add(std::llround(m_pressedAt), length);
		}
		else if (gesture == Gesture::Select)
		{
			releaseSelect(event);
		}
		else if (gesture == Gesture::Trim)
		{
			trim(event);
		}
		else if (gesture == Gesture::Zoom)
		{
			// A drag in the ruler is one step of the zoom history, however far it went (p. 101).
			recordZoom(m_zoomBefore);
		}
		else if (gesture == Gesture::ZoomBox)
		{
			if (Rml::Element* rect = m_rectangle.get())
				rect->SetClass("shown", false);
			if (m_dragged)
			{
				// The rectangle's stretch of time across, in one step of the zoom history (p. 101).
				const double at = ticksAt(event, m_laneLeft, m_laneWidth);
				zoomTo(std::min(m_pressedAt, at), std::max(m_pressedAt, at));
			}
			else
			{
				// A click without a drag zooms in by 2 around it, with Alt (Opt) out, in one step of the zoom
				// history (p. 101); a double click takes that step back again.
				m_clickView = {m_zoom.from(), m_zoom.length()};
				m_clickRedo = m_zoomRedo;
				m_clickUndo = m_zoomUndo.size();
				zoomAround(m_pressAlt ? 2.0 : 0.5, m_pressedAt,
					(m_pressedAt - static_cast<double>(m_zoom.from())) / static_cast<double>(m_zoom.length()));
			}
		}
		else if (gesture == Gesture::Values)
		{
			std::map<std::pair<uint64_t, std::string>, Json> changes;
			for (const Row& row : m_rows)
			{
				const auto found = m_values.find(row.key());
				if (found == m_values.end())
					continue;
				Json change = {{"id", row.id}};
				if (row.isNote())
					change["velocity"] =
						std::max(std::round(found->second * g_maxVelocity), static_cast<double>(g_minVelocity)) /
						g_maxVelocity;
				else if (row.type == "program")
					change["number"] = std::lround(found->second * g_maxVelocity);
				else
					change["value"] = found->second;
				changes[{row.part, row.isNote() ? "note.set" : "controller.set"}].push_back(change);
			}
			m_values.clear();
			edit(std::move(changes));
		}
		else if (gesture == Gesture::Resize && m_pressed)
		{
			// Gives the selected notes as much more or less length as the pressed one's end went, snapped (p. 1255).
			const int64_t end = m_pressed->start + m_pressed->length;
			const int64_t delta = snap(static_cast<double>(end) + ticksAt(event, m_laneLeft, m_laneWidth) - m_pressedAt,
									  static_cast<double>(end)) -
				end;
			std::map<std::pair<uint64_t, std::string>, Json> changes;
			for (const Row* row : selectedRows())
				if (row->editable && row->isNote() && delta != 0)
					changes[{row->part, "note.set"}].push_back(
						{{"id", row->id}, {"length", std::max<int64_t>(row->length + delta, 1)}});
			edit(std::move(changes));
		}
		else if (gesture == Gesture::Move && m_pressed)
		{
			// Moves the selected events by as far as the pressed one went, snapped, or with Alt (Opt) held at the
			// press copies them there (p. 1255).
			const int64_t delta =
				snap(static_cast<double>(m_pressed->start) + ticksAt(event, m_laneLeft, m_laneWidth) - m_pressedAt,
					static_cast<double>(m_pressed->start)) -
				m_pressed->start;
			if (delta == 0)
				return;
			std::map<std::pair<uint64_t, std::string>, Json> changes;
			std::vector<MidiEvent> copied;
			for (const Row* row : selectedRows())
			{
				if (!row->editable)
					continue;
				if (row->start + delta < row->partStart)
					return; // nothing moves before its part
				if (m_copy)
					copied.push_back({row->part, row->id, row->isNote()});
				else
					changes[{row->part, row->isNote() ? "note.set" : "controller.set"}].push_back(
						{{"id", row->id}, {"position", row->start + delta - row->partStart}});
			}
			for (const Json& command : copiesOf(m_project, copied, [delta](uint64_t& /*part*/, Json& event)
					 { event["position"] = event.at("position").get<int64_t>() + delta; }))
			{
				const std::string name = command.at("command").get<std::string>();
				const Json& parameters = command.at("parameters");
				changes[{parameters.at("part").get<uint64_t>(), name}] =
					parameters.at(name == "note.add" ? "notes" : "controllers");
			}
			edit(std::move(changes));
		}
	}
}
