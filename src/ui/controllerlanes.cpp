// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/controllerlanes.h"

#include "engine/document/serialize.h"
#include "engine/midi/articulationmaps.h"
#include "engine/midi/chords.h"
#include "engine/midi/controllerlanes.h"
#include "engine/midi/dynamics.h"
#include "engine/midi/midivalues.h"
#include "engine/midi/quantizesettings.h"
#include "platform/log.h"
#include "ui/articulationnames.h"
#include "ui/keyeditor.h"
#include "ui/localization.h"
#include "ui/presetdialog.h"
#include "ui/stringtable.h"
#include "ui/timeformat.h"
#include "ui/wheel.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <filesystem>
#include <map>
#include <set>
#include <tuple>
#include <utility>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		// MIDI 1.0 pitch bend's no bend, of its 14 bits.
		constexpr int64_t g_bendCenter = 8192;

		// The lanes' types as the menus list them (p. 1158), the controller events' first; controllers come after.
		constexpr std::array<std::pair<const char*, const char*>, 11> g_types = {{
			{"velocity", "controllerLane.type.velocity"},
			{"pitchBend", "controllerLane.type.pitchbend"},
			{"channelPressure", "controllerLane.type.aftertouch"},
			{"polyPressure", "controllerLane.type.polyPressure"},
			{"program", "controllerLane.type.programChange"},
			{"sysEx", "controllerLane.type.sysEx"},
			{"probability", "controllerLane.type.playProbability"},
			{"velocityVariance", "controllerLane.type.velocityVariance"},
			{"offVelocity", "controllerLane.type.offVelocity"},
			{"articulations", "controllerLane.type.articulations"},
			{"dynamics", "controllerLane.type.dynamics"},
		}};

		// The registered (RPN) and assignable (NRPN) controllers' lane types, as their menus are titled (p. 1165).
		constexpr std::array<std::pair<const char*, const char*>, 2> g_parameterKinds = {{
			{"registered", "controllerLane.registered"},
			{"assignable", "controllerLane.assignable"},
		}};

		bool isNoteLane(const std::string& type)
		{
			return type == "velocity" || type == "offVelocity" || type == "probability" || type == "velocityVariance";
		}

		// Whether a lane of the type shows events that have no value, only what they are, as blocks as high as the
		// lane (#737): SysEx messages and dynamics symbols.
		bool isSymbolLane(const std::string& type)
		{
			return type == "sysEx" || type == "dynamics";
		}

		// Whether a lane of the type shows the controller events of one number: a controller, a pitch, an RPN or
		// NRPN.
		bool lanePerNumber(const std::string& type)
		{
			return type == "controller" || type == "polyPressure" || type == "registered" || type == "assignable";
		}

		// The name of a lane's type and number, with the names of the MIDI device whose track the lanes show (#1870).
		std::string laneName(const std::string& type, int number, const ControllerNames& names,
			const std::string& device, const StringTable& strings)
		{
			if (type == "articulation")
				return strings.text("controllerLane.articulation");
			if (type == "registered" || type == "assignable" || type == "controller")
				return names.label(type, number, device);
			if (type == "polyPressure")
				return strings.text("controllerLane.polyPressure", {{"pitch", engine::midi::pitchName(number)}});
			for (const auto& [each, id] : g_types)
				if (type == each)
					return strings.text(id);
			return type;
		}

		// The same in RML: a controller's or a pitch's name is the user's data, which a translation leaves as it is.
		std::string laneNameRml(const std::string& type, int number, const ControllerNames& names,
			const std::string& device, const StringTable& strings)
		{
			if (type == "polyPressure")
				return localizedRml(
					strings, "controllerLane.polyPressure", {{"pitch", engine::midi::pitchName(number)}});
			if (type == "registered" || type == "assignable" || type == "controller")
				return R"(<span data-i18n-user="">)" +
					Rml::StringUtilities::EncodeRml(names.label(type, number, device)) + "</span>";
			return Rml::StringUtilities::EncodeRml(laneName(type, number, names, device, strings));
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

		Rml::Property percent(double value)
		{
			return {static_cast<float>(value), Rml::Unit::PERCENT};
		}

		// The layer of the key editor's marker lines (#2727) in every lane's area, after the grid's lines, which
		// placeMarkers fills.
		constexpr const char* g_markerLines = R"(<div class="lane-marker-lines"/>)";

		// How many of the area's first children are overlays that no item of the lane is: the layers of the marker
		// lines and of the grid's lines, and the pitch bend lane's semitones grid.
		int overlays(const Rml::Element& area)
		{
			int count = 0;
			while (count < area.GetNumChildren() &&
				(area.GetChild(count)->IsClassSet("lane-marker-lines") ||
					area.GetChild(count)->IsClassSet("editor-grid") ||
					area.GetChild(count)->IsClassSet("semitone-grid")))
				++count;
			return count;
		}

		Rml::Property dp(double value)
		{
			return {static_cast<float>(value), Rml::Unit::DP};
		}

		Rml::Property pixels(double value)
		{
			return {static_cast<float>(value), Rml::Unit::PX};
		}

		constexpr double g_pi = 3.14159265358979323846;

		// The most editor.set takes for lanesHeight, dp.
		constexpr int g_maxLanesHeight = 4000;
		// The note display's minimum height that a drag of the divider leaves, dp. Not in the stylesheet, so that in a
		// low editor the note display gives way and the lanes' footer stays inside the editor.
		constexpr int g_minNoteDisplay = 80;

		void setClass(Rml::Element* element, const char* name, bool set)
		{
			if (element != nullptr && element->IsClassSet(name) != set)
				element->SetClass(name, set);
		}

		// The events the lanes' root hears, also on the header host in the track list's row (setHeaderHost), whose
		// headers' presses and menus are the lanes' too.
		constexpr std::array<Rml::EventId, 8> g_laneEvents = {Rml::EventId::Mousedown, Rml::EventId::Mousemove,
			Rml::EventId::Click, Rml::EventId::Dblclick, Rml::EventId::Focus, Rml::EventId::Blur, Rml::EventId::Drag,
			Rml::EventId::Mousescroll};

		int64_t ticksOf(const Json& track, int64_t value, const TimeContext& time)
		{
			if (track.value("timeBase", std::string("musical")) == "linear")
				return time.tempo.toTicks(value, time.sampleRate);
			return value;
		}

		// A lane type's items for a menu: the types, named controllers and every controller by sixteen, but those the
		// MIDI Controller Setup hides, and the registered and assignable controllers it shows (p. 1165). A controller's
		// name is the user's data, which a translation leaves as it is.
		std::string typeItems(const std::bitset<128>& hidden, const Json& parameters, const ControllerNames& names,
			const std::string& device, const StringTable& strings)
		{
			std::string rml;
			// The rhombus before an item's name shows while the controller has events (markEvents, p. 1161).
			const std::string mark = R"(<svg class="icon lane-events" src="../icons/general-rhombus.svg"/>)";
			const auto item = [&mark](const std::string& type, int number, const std::string& content, bool user)
			{
				return R"(<menuitem lane-type=")" + type + R"(" lane-number=")" + std::to_string(number) + R"(")" +
					(user ? R"( data-i18n-user="")" : std::string()) + ">" + mark + content + "</menuitem>";
			};
			for (const auto& [type, id] : g_types)
				rml += item(type, 0, Rml::StringUtilities::EncodeRml(strings.text(id)), false);
			rml += "<menuseparator/>";
			// The controllers that have a name, the standard one or one of the user's (#1870).
			for (int number = 0; number < 128; ++number)
				if (!hidden.test(static_cast<size_t>(number)) && !names.name("controller", number, device).empty())
					rml += item("controller", number, laneNameRml("controller", number, names, device, strings), true);
			if (!hidden.all())
			{
				rml += "<menuitem>" + mark +
					Rml::StringUtilities::EncodeRml(strings.text("controllerLane.continuousControllers")) + "<menu>";
				for (int group = 0; group < 128; group += 16)
				{
					std::string items;
					for (int number = group; number < group + 16; ++number)
						if (!hidden.test(static_cast<size_t>(number)))
							items += item(
								"controller", number, laneNameRml("controller", number, names, device, strings), true);
					if (!items.empty())
						rml.append("<menuitem>")
							.append(mark)
							.append(localizedRml(strings, "controllerLane.ccRange",
								{{"first", std::to_string(group)}, {"last", std::to_string(group + 15)}}))
							.append("<menu>")
							.append(items)
							.append("</menu></menuitem>");
				}
				rml += "</menu></menuitem>";
			}
			for (const auto& [type, titleId] : g_parameterKinds)
			{
				std::string items;
				for (const Json& number : parameters.value(type, Json::array()))
					items += item(
						type, number.get<int>(), laneNameRml(type, number.get<int>(), names, device, strings), true);
				if (!items.empty())
					rml.append(R"(<menuitem lane-kinds=")")
						.append(type)
						.append(R"(">)")
						.append(mark)
						.append(Rml::StringUtilities::EncodeRml(strings.text(titleId)))
						.append("<menu>")
						.append(items)
						.append("</menu></menuitem>");
			}
			return rml;
		}

		// With a command, the item shows its keys (ui/mainmenu.h, key-command).
		std::string actionItem(
			const StringTable& strings, const char* action, const char* textId, const char* command = nullptr)
		{
			return std::string(R"(<menuitem lane-action=")") + action +
				(command != nullptr ? std::string(R"(" key-command=")") + command : std::string()) + R"(">)" +
				Rml::StringUtilities::EncodeRml(strings.text(textId)) + "</menuitem>";
		}

		// The controls on the Articulations lane (pp. 1287-1288): their action, title and icon.
		constexpr std::array<std::tuple<const char*, const char*, const char*>, 3> g_articulationControls = {{
			{"collapseGroups", "controllerLane.collapseGroups", "lane-collapse-groups.svg"},
			{"expandGroups", "controllerLane.expandGroups", "lane-expand-groups.svg"},
			{"soundSlots", "controllerLane.soundSlots", "lane-sound-slots.svg"},
		}};

		// The controller value of an event as a lane shows it, 0 to 1: a program change's program.
		double eventValue(const Json& event)
		{
			if (event.at("type") == "program")
				return event.at("number").get<double>() / 127.0;
			return event.value("value", 0.0);
		}

		// What an event on a lane of events without a value shows: a SysEx message's bytes or a dynamics symbol.
		std::string eventText(const Json& event)
		{
			if (event.at("type") == "dynamics")
				return event.at("dynamics").get<std::string>();
			std::string text;
			for (const int byte : event.at("data").get<std::vector<int>>())
				text += Rml::CreateString(text.empty() ? "%02X" : " %02X", byte);
			return text;
		}

		double noteValue(const Json& note, const std::string& type)
		{
			if (type == "offVelocity")
				return note.at("releaseVelocity").get<double>();
			if (type == "probability")
				return note.value("probability", 1.0);
			if (type == "velocityVariance")
				return (note.value("velocityVariance", 0.0) + 1.0) / 2.0; // -1 at the bottom, 0 in the middle
			return note.at("velocity").get<double>();
		}

		// The articulation of a map by name, or null: an articulation that isn't the map's doesn't show (p. 1291).
		const Json* articulationOf(const Json& map, const std::string& name)
		{
			for (const Json& articulation : map.at("articulations"))
				if (articulation.at("name") == name)
					return &articulation;
			return nullptr;
		}

		// Whether a slot's color (#rrggbb) is light, by its relative luminance: the themes write the slot's name on it
		// in a dark color then, else in a light one (#1498), as tools/skin/generate.py does on the accent color.
		bool lightColor(const std::string& color)
		{
			if (color.size() != 7 || color[0] != '#')
				return false;
			const auto channel = [&color](size_t at)
			{
				const double value = std::stoi(color.substr(at, 2), nullptr, 16) / 255.0;
				return value <= 0.04045 ? value / 12.92 : std::pow((value + 0.055) / 1.055, 2.4);
			};
			return (0.2126 * channel(1)) + (0.7152 * channel(3)) + (0.0722 * channel(5)) > 0.4;
		}

		// A display value as the lane's field: the velocity variance from -1 to 1.
		double fieldValue(const std::string& type, double value)
		{
			return type == "velocityVariance" ? (2.0 * value) - 1.0 : value;
		}

		// The pitchbendGrid JSON as the engine's struct, as track.set and project.get list it (#737).
		engine::PitchbendGrid gridOf(const Json& grid)
		{
			engine::PitchbendGrid result;
			result.show = grid.value("show", false);
			result.snap = grid.value("snap", false);
			result.up = grid.value("up", 2);
			result.down = grid.value("down", -2);
			result.link = grid.value("link", true);
			return result;
		}
	}

	std::string ControllerLanes::displayName(const std::string& type, int number) const
	{
		return laneName(type, number, m_names, m_device, m_strings);
	}

	int64_t controllerValueMidi1(double value)
	{
		return engine::midi::controllerToMidi1(
			static_cast<uint32_t>(std::llround(value * engine::g_maxControllerValue)));
	}

	int64_t pitchBendValueMidi1(double value)
	{
		return engine::midi::pitchBendToMidi1(
				   static_cast<uint32_t>(std::llround(value * engine::g_maxControllerValue))) -
			g_bendCenter;
	}

	int64_t parameterValueMidi1(double value)
	{
		return engine::midi::scaleDown(
			static_cast<uint32_t>(std::llround(value * engine::g_maxControllerValue)), 32, 14);
	}

	bool controllerTypeCanCurve(const std::string& type)
	{
		return type == "controller" || type == "pitchBend" || type == "channelPressure" || type == "polyPressure" ||
			type == "registered" || type == "assignable";
	}

	int ControllerLanes::rampSegments(const Item& item)
	{
		if (!item.ramp)
			return 0;
		return item.bend == 0.0 && !item.dragged ? 1 : 16;
	}

	double ControllerLanes::rampAt(const Item& item, double share)
	{
		const double travel = engine::midi::rampShare(share, item.bend, item.value >= item.rampValue);
		return item.rampValue + ((item.value - item.rampValue) * travel);
	}

	ControllerLanes::ControllerLanes(
		EngineBinding& binding, const StringTable& strings, Rml::Element& root, std::string view)
		: m_binding(binding), m_strings(strings), m_names(binding,
													  [this]
													  {
														  refreshMenus();
														  render();
													  }),
		  m_root(root.GetObserverPtr()), m_name(std::move(view)), m_menuSuffix(menuIdSuffix(m_name))
	{
		// A focus zone in the key editor's: the key editor's Cut, Copy, Paste and Delete keys and the menu bars'
		// items, which run in it while a lane has the keyboard focus, tell the lane from the note display
		// (KeyEditor::cutSelected).
		root.SetAttribute("focuszone", "controllerLanes");
		root.SetInnerRML(std::string(R"(<div class="controller-lanes-divider"/><div class="controller-lane-list"/>)"
									 R"(<div class="controller-lanes-footer">)") +
			R"(<button id="controller-lane-create" menu="controller-create-menu)" + m_menuSuffix + R"(" title=")" +
			Rml::StringUtilities::EncodeRml(m_strings.text("controllerLane.create")) + R"(">+</button>)" +
			R"(<button id="controller-lane-setup" menu="controller-setup-menu)" + m_menuSuffix + R"(" title=")" +
			Rml::StringUtilities::EncodeRml(m_strings.text("controllerLane.setup")) + R"(">)" +
			Rml::StringUtilities::EncodeRml(m_strings.text("controllerLane.setupShort")) + "</button></div>" +
			// The project cursor over the lanes, which the in-place editor's lie under the project window's.
			(m_name.rfind("inPlace:", 0) == 0
					? std::string()
					: R"(<div class="controller-lanes-cursor"><div class="project-cursor off"/></div>)"));
		Rml::ElementDocument* document = root.GetOwnerDocument();
		for (const auto& [id, items] : menus())
		{
			const Rml::ElementPtr holder = document->CreateElement("div");
			holder->SetInnerRML(std::string(R"(<menu id=")") + id + m_menuSuffix + R"(">)" + items + "</menu>");
			Rml::Element* menu = document->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
			menu->AddEventListener(Rml::EventId::Click, this);
			m_menus.push_back(menu->GetObserverPtr());
		}
		// The mouseup that ends a gesture goes to the window's context (listen), so that it ends wherever in the window
		// the mouse goes up.
		for (const Rml::EventId event : g_laneEvents)
			root.AddEventListener(event, this);

		// The presets (p. 1166) and the controllers the MIDI Controller Setup hides (p. 1165) are user settings.
		m_subscriptions.push_back(m_binding.on("settings.changed",
			[this](const engine::Event& event)
			{
				const Json& values = event.data.at("values");
				if (const auto presets = values.find("ui.controllerLanePresets"); presets != values.end())
				{
					m_presets = *presets;
					m_presetsKnown = true;
					render();
				}
				m_hiddenKnown = m_hiddenKnown || values.contains("ui.hiddenControllers");
				m_parametersKnown = m_parametersKnown || values.contains("ui.parameterControllers");
				if (const auto curve = values.find("midi.newControllerEvents"); curve != values.end())
				{
					m_newControllerEvents = curve->get<std::string>();
					m_newControllerEventsKnown = true;
					render();
				}
				setControllers(values);
			}));
		// The lanes' values at the project cursor (p. 1166) follow it, and while playing the playback position, which
		// moves without transport.changed.
		const auto follow = [this](const Json& status)
		{
			const int64_t moved = status.at("position").get<int64_t>();
			const bool playing = status.at("playing").get<bool>();
			const bool cursorMoved = moved != m_cursor || playing != m_playing;
			m_cursor = moved;
			m_playing = playing;
			showValues();
			placeCursor();
			followPlayback();
			if (cursorMoved && m_cursorChanged)
				m_cursorChanged();
		};
		m_subscriptions.push_back(
			m_binding.on("transport.changed", [follow](const engine::Event& event) { follow(event.data); }));
		m_binding.send("transport.get", Json::object(),
			[follow, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					follow(result.value);
			});
		m_binding.send("settings.get", {{"key", "ui.controllerLanePresets"}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok() || m_presetsKnown) // gone, or newer changes win
					return;
				m_presets = result.value.at("value");
				render();
			});
		m_binding.send("settings.get", {{"key", "ui.hiddenControllers"}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok() && !m_hiddenKnown)
					setControllers({{"ui.hiddenControllers", result.value.at("value")}});
			});
		m_binding.send("settings.get", {{"key", "ui.parameterControllers"}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok() && !m_parametersKnown)
					setControllers({{"ui.parameterControllers", result.value.at("value")}});
			});
		m_binding.send("settings.get", {{"key", "midi.newControllerEvents"}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok() || m_newControllerEventsKnown) // gone, or newer changes win
					return;
				m_newControllerEvents = result.value.at("value").get<std::string>();
				render();
			});
		m_subscriptions.push_back(m_binding.on("project.reset",
			[this](const engine::Event&)
			{
				if (auto* dialog = dynamic_cast<Rml::ElementDocument*>(m_eventDialog.get());
					dialog != nullptr && dialog->GetParentNode() != nullptr)
					dialog->Close();
				m_eventDialog.reset();
			}));
	}

	std::array<std::pair<const char*, std::string>, 7> ControllerLanes::menus() const
	{
		std::string symbols; // the loudest on top, as Up and the wheel go
		for (size_t symbol = engine::g_dynamicsSymbols; symbol-- > 0;)
			symbols.append(R"(<menuitem lane-dynamics=")")
				.append(std::to_string(symbol))
				.append(R"(" data-i18n-user="">)")
				.append(engine::midi::dynamicsName(symbol))
				.append("</menuitem>");
		return {{
			{"controller-lane-menu",
				typeItems(m_hidden, m_parameterControllers, m_names, m_device, m_strings) + "<menuseparator/>" +
					actionItem(m_strings, "selectAll", "controllerLane.selectAll") +
					actionItem(m_strings, "remove", "controllerLane.removeLane") + "<menuseparator/>" +
					actionItem(m_strings, "applyProbability", "controllerLane.applyProbability") +
					actionItem(m_strings, "resetProbability", "controllerLane.resetProbability") +
					actionItem(m_strings, "applyVariance", "controllerLane.applyVariance") +
					actionItem(m_strings, "resetVariance", "controllerLane.resetVariance")},
			{"controller-create-menu",
				typeItems(m_hidden, m_parameterControllers, m_names, m_device, m_strings) + "<menuseparator/>" +
					actionItem(m_strings, "showUsed", "controllerLane.showUsed") +
					actionItem(m_strings, "velocityOnly", "controllerLane.velocityOnly") +
					actionItem(m_strings, "toggle", "controllerLane.toggleLanes")},
			{"controller-setup-menu", ""},
			// What a right click below a lane's name opens (pp. 1160, 1261): the lanes to add, this one to remove, and
			// Cut, Copy, Paste and Paste at Origin for the selected controller events (p. 1160).
			{"controller-lane-context-menu",
				typeItems(m_hidden, m_parameterControllers, m_names, m_device, m_strings) + "<menuseparator/>" +
					actionItem(m_strings, "remove", "controllerLane.removeLane") + "<menuseparator/>" +
					actionItem(m_strings, "cut", "menu.edit.cut", "keyEditor.cut") +
					actionItem(m_strings, "copy", "menu.edit.copy", "keyEditor.copy") +
					actionItem(m_strings, "paste", "menu.edit.paste", "keyEditor.paste") +
					actionItem(m_strings, "pasteAtOrigin", "menu.edit.pasteAtOrigin")},
			// The event pop-up menu of a direction on the Articulations lane (p. 1290), Reset checked on a reset.
			{"controller-articulation-menu",
				R"(<menuitem type="toggle" lane-action="reset">)" +
					Rml::StringUtilities::EncodeRml(m_strings.text("controllerLane.reset")) + "</menuitem>"},
			// A poly pressure lane's pitch menu (p. 1180), which render fills.
			{"controller-pitch-menu", ""},
			// The symbols of a dynamics event's triangle (p. 1177).
			{"controller-dynamics-menu", symbols},
		}};
	}

	void ControllerLanes::setPlaybackPosition(std::function<int64_t()> read)
	{
		m_playbackPosition = std::move(read);
		m_position.reset();
		followPlayback();
	}

	void ControllerLanes::followPlayback()
	{
		if (!m_playing || !m_playbackPosition)
			m_position.reset();
		else if (!m_position)
			m_position = m_binding.watch<int64_t>(m_root.get(), m_playbackPosition,
				[this](const int64_t& sample)
				{
					if (m_cursor == sample)
						return;
					m_cursor = sample;
					showValues();
					placeCursor();
					if (m_cursorChanged)
						m_cursorChanged();
				});
	}

	void ControllerLanes::setControllers(const Json& values)
	{
		const auto hidden = values.find("ui.hiddenControllers");
		const auto parameters = values.find("ui.parameterControllers");
		if (hidden == values.end() && parameters == values.end())
			return;
		if (hidden != values.end())
		{
			m_hidden.reset();
			for (const Json& number : *hidden)
				m_hidden.set(number.get<size_t>() % m_hidden.size());
		}
		if (parameters != values.end())
			m_parameterControllers = *parameters;
		refreshMenus();
	}

	void ControllerLanes::refreshMenus()
	{
		// The setup and pitch menus, which render fills, stay.
		const auto items = menus();
		for (size_t i = 0; i < items.size() && i < m_menus.size(); ++i)
			if (Rml::Element* menu = m_menus[i].get(); menu != nullptr && i != 2 && i != 5)
				menu->SetInnerRML(items.at(i).second);
		markEvents(); // the new items' rhombus
	}

	ControllerLanes::~ControllerLanes()
	{
		listen(false);
		if (Rml::Element* root = m_root.get())
			for (const Rml::EventId event : g_laneEvents)
				root->RemoveEventListener(event, this);
		// The header host in the track list's row outlives the lanes: take the listeners off it, and leave the host
		// to the track list, which drops it with the row.
		if (Rml::Element* host = m_headerHost.get())
			for (const Rml::EventId event : g_laneEvents)
				host->RemoveEventListener(event, this);
		for (const Rml::ObserverPtr<Rml::Element>& menu : m_menus)
			if (Rml::Element* element = menu.get())
			{
				element->RemoveEventListener(Rml::EventId::Click, this);
				if (Rml::Element* parent = element->GetParentNode())
					parent->RemoveChild(element);
			}
		if (Rml::Element* dialog = m_dialog.get())
			dialog->RemoveEventListener(Rml::EventId::Click, this);
	}

	void ControllerLanes::setHeaderHost(Rml::Element* host)
	{
		if (m_headerHost.get() == host)
			return;
		if (Rml::Element* old = m_headerHost.get())
		{
			for (const Rml::EventId event : g_laneEvents)
				old->RemoveEventListener(event, this);
			old->SetInnerRML(""); // the headers of these lanes, if the row outlived them
		}
		m_headerHost = host != nullptr ? host->GetObserverPtr() : Rml::ObserverPtr<Rml::Element>();
		m_headersRml.clear();
		m_headersPlace = {0.0, 0.0};
		setClass(m_root.get(), "headers-out", host != nullptr);
		if (host != nullptr)
		{
			for (const Rml::EventId event : g_laneEvents)
				host->AddEventListener(event, this);
			render(); // fills the host now
		}
	}

	void ControllerLanes::placeHeaders()
	{
		Rml::Element* host = m_headerHost.get();
		Rml::Element* root = m_root.get();
		if (host == nullptr || root == nullptr)
			return;
		Rml::Element* row = host->GetParentNode();
		Rml::Element* list = root->QuerySelector(".controller-lane-list");
		if (row == nullptr || list == nullptr)
			return;
		const Rml::Context* context = root->GetContext();
		const float ratio = context != nullptr ? context->GetDensityIndependentPixelRatio() : 1.0F;
		// The host is as high as the lane list and starts where it does in the track's row; each header in it lies at
		// its lane's height, scrolled with the list.
		const float listY = list->GetAbsoluteOffset(Rml::BoxArea::Border).y;
		const float rowY = row->GetAbsoluteOffset(Rml::BoxArea::Border).y;
		const std::pair<double, double> place{(listY - rowY) / ratio, list->GetClientHeight() / ratio};
		if (place != m_headersPlace)
		{
			host->SetProperty(Rml::PropertyId::Top, dp(place.first));
			host->SetProperty(Rml::PropertyId::Height, dp(place.second));
			m_headersPlace = place;
		}
		// GetAbsoluteOffset counts the list's own scroll, so the lane's offset in it is where the header lies.
		const int children = std::min(host->GetNumChildren(), list->GetNumChildren());
		for (int i = 0; i < children; ++i)
		{
			Rml::Element* header = host->GetChild(i);
			Rml::Element* lane = list->GetChild(i);
			const float laneY = lane->GetAbsoluteOffset(Rml::BoxArea::Border).y - listY;
			const float height = lane->GetBox().GetSize(Rml::BoxArea::Border).y;
			header->SetProperty(Rml::PropertyId::Top, dp(laneY / ratio));
			header->SetProperty(Rml::PropertyId::Height, dp(height / ratio));
		}
	}

	void ControllerLanes::setTool(std::string tool, std::string lineMode)
	{
		const bool changed = tool != m_tool;
		m_tool = std::move(tool);
		m_lineMode = std::move(lineMode);
		// The controller event editor's smart controls (p. 1187) go with the object selection tool.
		if (changed && m_tool != "objectSelection" && m_editor)
			closeEditor();
		if (changed)
			render(); // the directions' arrows are the object selection tool's
	}

	void ControllerLanes::show(
		const Json& project, const Json& view, int64_t from, int64_t to, const std::vector<bool>& shown)
	{
		const bool opened = m_view.empty();
		const std::vector<Lane> before = m_lanes;
		m_view = view;
		m_from = from;
		m_to = std::max(to, from + 1);
		m_parts.clear();
		m_partIndex.clear();
		m_noteSelection.clear();
		m_attributeSelection.clear();
		m_controllerSelection.clear();
		m_lanes.clear();
		m_maps.clear();
		for (const Json& map : project.value("articulationMaps", Json::array()))
			m_maps[map.at("id").get<uint64_t>()] = map;
		const std::string grid = project.value("quantize", Json::object()).value("grid", std::string("1/16"));
		m_grid = engine::midi::noteValueFromString(grid).value_or(engine::midi::NoteValue{}).ticks();
		const auto midiParts = project.find("midiParts");
		if (midiParts != project.end() && m_view.contains("parts"))
		{
			// Indexed once here, not for every lane on every render.
			m_time = projectTime(project);
			const TimeContext& time = m_time;
			std::map<uint64_t, const Json*> tracks;
			for (const Json& track : project.at("tracks"))
				tracks[track.at("id").get<uint64_t>()] = &track;
			std::map<uint64_t, const Json*> parts;
			for (const Json& part : *midiParts)
				parts[part.at("id").get<uint64_t>()] = &part;
			const auto editable = m_view.at("editable").get<std::set<uint64_t>>();
			for (const Json& id : m_view.at("parts"))
				if (const auto found = parts.find(id.get<uint64_t>()); found != parts.end())
				{
					const Json& part = *found->second;
					const Json& track = *tracks.at(part.at("track").get<uint64_t>());
					const auto position = part.at("position").get<int64_t>();
					m_partIndex[found->first] = m_parts.size();
					m_parts.push_back({found->first, ticksOf(track, position, time),
						ticksOf(track, position + part.at("length").get<int64_t>(), time),
						editable.count(found->first) != 0, part, track.value("articulationMap", uint64_t{0}),
						track.at("id").get<uint64_t>(), track.value("pitchbendGrid", Json::object()),
						track.value("dynamicsMapping", Json::object()).value("active", false)});
					if (!shown.empty())
					{
						Json& notes = m_parts.back().json.at("notes");
						notes.erase(std::remove_if(notes.begin(), notes.end(), [&shown](const Json& note)
										{ return !shown.at(note.at("pitch").get<size_t>()); }),
							notes.end());
					}
				}
			for (const Json& selected : m_view.value("selection", Json::array()))
			{
				const std::pair<uint64_t, uint64_t> note{
					selected.at("part").get<uint64_t>(), selected.at("note").get<uint64_t>()};
				m_noteSelection.insert(note);
				// The attributes selected of it on the lane, where not all are (#1688).
				if (const auto names = selected.find("articulations"); names != selected.end())
					m_attributeSelection[note] = names->get<std::set<std::string>>();
			}
			for (const Json& selected : m_view.value("controllerSelection", Json::array()))
				m_controllerSelection.emplace(
					selected.at("part").get<uint64_t>(), selected.at("controller").get<uint64_t>());
			for (const Json& lane : m_view.value("lanes", Json::array()))
				m_lanes.push_back({lane.at("type").get<std::string>(), lane.value("number", 0)});
			// The pitchbend lane's semitones grid comes from the active part's track, else the first part's (#737,
			// pp. 1173-1176: the grid settings only affect their track).
			m_gridTrack = 0;
			if (const auto active = m_view.find("activePart"); active != m_view.end())
				for (const Part& part : m_parts)
					if (part.id == active->get<uint64_t>())
						m_gridTrack = part.track;
			if (m_gridTrack == 0 && !m_parts.empty())
				m_gridTrack = m_parts.front().track;
			m_pitchbendGrid = Json::object();
			m_dynamicsActive = false;
			for (const Part& part : m_parts)
				if (part.track == m_gridTrack)
				{
					m_pitchbendGrid = part.grid;
					m_dynamicsActive = part.dynamics;
					break;
				}
			// The names of that track's MIDI device (#1870).
			if (std::string device = ControllerNames::deviceOf(project, m_gridTrack); device != m_device)
			{
				m_device = std::move(device);
				refreshMenus();
			}
		}
		// The lane with the keys keeps them when other lanes come or go, or it changes its type, except to a note
		// lane's, whose keys are the notes'.
		if (m_keyLane && m_lanes.size() != before.size())
		{
			const Lane keys = *m_keyLane < before.size() ? before[*m_keyLane] : Lane{};
			const auto found = std::find_if(m_lanes.begin(), m_lanes.end(),
				[&keys](const Lane& lane) { return lane.type == keys.type && lane.number == keys.number; });
			m_keyLane.reset();
			if (found != m_lanes.end())
				m_keyLane = static_cast<size_t>(found - m_lanes.begin());
		}
		if (m_keyLane && (*m_keyLane >= m_lanes.size() || isNoteLane(m_lanes[*m_keyLane].type)))
			m_keyLane.reset();
		// The controller event editor (p. 1187) stays only while its lane still has selected events in its range.
		if (m_editor && !editorValid())
			m_editor.reset();
		// A newly selected note sets the pitch of the topmost poly pressure lane (p. 1179), not the selection the
		// editor opens with; once the note is in the project, which can come after the view.
		const Json selection = m_view.value("selection", Json::array());
		const std::optional<int> pitch = selectedPitch();
		if (opened || selection.empty())
		{
			m_followedSelection = selection;
		}
		else if (pitch && selection != m_followedSelection)
		{
			m_followedSelection = selection;
			std::vector<Lane> lanes = m_lanes;
			const auto topmost =
				std::find_if(lanes.begin(), lanes.end(), [](const Lane& lane) { return lane.type == "polyPressure"; });
			if (topmost != lanes.end() && topmost->number != *pitch)
			{
				topmost->number = *pitch;
				Json json = Json::array();
				for (const Lane& lane : lanes)
					json.push_back(laneSpec(lane));
				setView({{"lanes", json}});
			}
		}
		render();
	}

	std::optional<int> ControllerLanes::selectedPitch() const
	{
		const Json selection = m_view.value("selection", Json::array());
		if (!selection.empty())
			if (const Json* part = partJson(selection.at(0).at("part").get<uint64_t>()))
				for (const Json& note : part->at("notes"))
					if (note.at("id") == selection.at(0).at("note"))
						return note.at("pitch").get<int>();
		return std::nullopt;
	}

	const Json* ControllerLanes::partJson(uint64_t id) const
	{
		const auto found = m_partIndex.find(id);
		return found != m_partIndex.end() ? &m_parts[found->second].json : nullptr;
	}

	bool ControllerLanes::noteSelected(uint64_t part, uint64_t note) const
	{
		return m_noteSelection.count({part, note}) != 0;
	}

	int ControllerLanes::laneChannel(const Lane& lane, const Part& part, int64_t from, int64_t to) const
	{
		std::optional<int> first;
		for (const Item& item : items(lane))
			if (item.part == part.id)
			{
				if (item.start >= from && item.start <= to)
					return item.channel;
				if (!first)
					first = item.channel;
			}
		return first.value_or(0);
	}

	// The lane's bars or steps, by part and position.
	std::vector<ControllerLanes::Item> ControllerLanes::items(const Lane& lane) const
	{
		std::vector<Item> found;
		const Json* map = lane.type == "articulations" ? laneMap() : nullptr;
		for (const Part& part : m_parts)
		{
			if (map != nullptr)
			{
				// The Articulations lane's events are its map's directions (#1498).
				if (part.map == map->at("id"))
					for (const Json& event : part.json.at("controllers"))
						if (const Json* articulation = event.at("type") == "articulation"
								? articulationOf(*map, event.value("articulation", std::string()))
								: nullptr;
							articulation != nullptr && articulation->at("type") == "direction")
						{
							const uint64_t id = event.at("id").get<uint64_t>();
							const int64_t start = part.start + event.at("position").get<int64_t>();
							found.push_back({part.id, id, start, start, 0.0, 0, part.editable,
								m_controllerSelection.count({part.id, id}) != 0, std::string()});
						}
				continue;
			}
			if (isNoteLane(lane.type))
			{
				for (const Json& note : part.json.at("notes"))
				{
					const uint64_t id = note.at("id").get<uint64_t>();
					const int64_t start = part.start + note.at("position").get<int64_t>();
					found.push_back({part.id, id, start, start, noteValue(note, lane.type), 0, part.editable,
						noteSelected(part.id, id), std::string()});
				}
				continue;
			}
			std::vector<Item> events;
			for (const Json& event : part.json.at("controllers"))
			{
				if (event.at("type") != lane.type ||
					(lanePerNumber(lane.type) && event.value("number", 0) != lane.number))
					continue;
				const uint64_t id = event.at("id").get<uint64_t>();
				Item item{part.id, id, part.start + event.at("position").get<int64_t>(), part.end, eventValue(event),
					event.value("channel", 0), part.editable, m_controllerSelection.count({part.id, id}) != 0,
					std::string(), event.value("muted", false)};
				item.ramp = !item.muted && event.value("curve", std::string("step")) == "ramp";
				item.bend = event.value("bend", 0.0);
				if (isSymbolLane(lane.type))
				{
					item.value = 1.0; // as high as the lane
					item.text = eventText(event);
				}
				events.push_back(std::move(item));
			}
			std::stable_sort(
				events.begin(), events.end(), [](const Item& a, const Item& b) { return a.start < b.start; });
			for (size_t i = 0; i < events.size(); ++i)
			{
				// A value holds until the next event, and a muted event neither plays nor ends the value before it:
				// that one goes on through it to the next event that plays (#1799, #2454).
				size_t next = i + 1;
				if (!events[i].muted)
					while (next < events.size() && events[next].muted)
						++next;
				if (next < events.size())
					events[i].end = events[next].start;
				// A ramp goes from the last event that plays before it (pp. 1181-1182); a curve-capable event after
				// another has the handle between them that double-clicking changes its curve type with.
				if (!events[i].muted && controllerTypeCanCurve(lane.type))
				{
					size_t previous = i;
					while (previous > 0 && events[previous - 1].muted)
						--previous;
					if (previous > 0 && events[previous - 1].start < events[i].start)
					{
						events[i].curveHandle = true;
						events[i].curveFrom = events[previous - 1].start;
						events[i].curveFromValue = events[previous - 1].value;
					}
					if (events[i].ramp)
					{
						if (!events[i].curveHandle)
						{
							events[i].ramp = false;
						}
						else
						{
							events[i].rampFrom = events[i].curveFrom;
							events[i].rampValue = events[i].curveFromValue;
						}
					}
				}
			}
			found.insert(found.end(), events.begin(), events.end());
		}
		return found;
	}

	void ControllerLanes::render()
	{
		Rml::Element* root = m_root.get();
		if (root == nullptr)
			return;
		const bool shown = m_view.value("showLanes", true);
		if (root->IsClassSet("lanes-hidden") == shown)
			root->SetClass("lanes-hidden", !shown);
		std::string rml;
		std::string headers; // the headers for the track list's row, when setHeaderHost gave one
		m_items.clear();
		for (size_t i = 0; i < m_lanes.size(); ++i)
		{
			const Lane& lane = m_lanes[i];
			const std::string index = std::to_string(i);
			const bool notes = isNoteLane(lane.type);
			// The lane's header, with its lane in an attribute, so that a press in the row's copy of it finds the
			// lane (withAttribute walks up past the editor's root, which the row's host is not under).
			std::string header = R"(<div class="controller-lane-header" contextmenu="controller-lane-context-menu)";
			header += m_menuSuffix;
			header += R"(" lane=")";
			header += index;
			header += R"(" lane-kind=")";
			header += lane.type;
			header += R"("><button class="controller-lane-type" lane-menu=")";
			header += index;
			header += R"(" menu="controller-lane-menu)";
			header += m_menuSuffix;
			header += R"(">)";
			header += laneNameRml(lane.type, lane.number, m_names, m_device, m_strings);
			header += "</button>";
			// The value at the project cursor below the menu (p. 1166), which showValues fills.
			if (lane.type != "articulations")
				header += R"(<div class="controller-lane-value"/>)";
			// A poly pressure lane's pitch, whose menu shows another one (p. 1180).
			if (lane.type == "polyPressure")
				header += R"(<button class="poly-pressure-pitch" lane-menu=")" + index +
					R"(" menu="controller-pitch-menu)" + m_menuSuffix + R"(" data-i18n-user="">)" +
					Rml::StringUtilities::EncodeRml(engine::midi::pitchName(lane.number)) + "</button>";
			// The pitchbend lane's controls beside its name (pp. 1174-1175): Snap Pitchbend Events and Set up Grid.
			if (lane.type == "pitchBend")
			{
				header += R"(<div class="pitchbend-controls"><button class="pitchbend-control)";
				if (m_pitchbendGrid.value("snap", false))
					header += " on";
				header += R"(" lane-action="snapPitchbend" title=")" +
					Rml::StringUtilities::EncodeRml(m_strings.text("controllerLane.snapEvents")) + R"(">)" +
					Rml::StringUtilities::EncodeRml(m_strings.text("controllerLane.snap")) +
					R"(</button><button class="pitchbend-control" lane-action="setupGrid" title=")" +
					Rml::StringUtilities::EncodeRml(m_strings.text("controllerLane.gridSetup")) + R"(">)" +
					Rml::StringUtilities::EncodeRml(m_strings.text("controllerLane.grid")) + R"(</button></div>)";
			}
			// The Dynamics lane's: whether the track's dynamics mapping plays its symbols, and its setup (p. 1178).
			if (lane.type == "dynamics")
			{
				header += R"(<div class="pitchbend-controls"><button class="pitchbend-control)";
				if (m_dynamicsActive)
					header += " on";
				header += R"(" lane-action="mapDynamics" title=")" +
					Rml::StringUtilities::EncodeRml(m_strings.text("controllerLane.dynamicsMapTitle")) + R"(">)" +
					Rml::StringUtilities::EncodeRml(m_strings.text("controllerLane.dynamicsMap")) +
					R"(</button><button class="pitchbend-control" lane-action="setupDynamics" title=")" +
					Rml::StringUtilities::EncodeRml(m_strings.text("controllerLane.dynamicsSetupTitle")) + R"(">)" +
					Rml::StringUtilities::EncodeRml(m_strings.text("controllerLane.dynamicsSetup")) +
					R"(</button></div>)";
			}
			rml += R"(<div class="controller-lane" lane=")";
			rml += index;
			rml += R"(" lane-kind=")";
			rml += lane.type;
			rml += R"(">)";
			// The lane's header and area in a row of their own, under the frame the themes draw while the lane has the
			// keyboard focus, over the lane without taking room (#1688, #2866).
			rml += R"(<div class="controller-lane-row">)";
			if (lane.type == "articulations")
			{
				// The articulations' labels beside their rows, under the lane's name beside the sound slots lane: what
				// an articulation shows in place of its name, its name as the tooltip; a collapsed group's name beside
				// its row (#1580, #3381). A click on a label collapses or expands its group.
				if (const Json* map = laneMap())
				{
					const std::set<int> collapsed = collapsedGroups();
					std::set<int> done;
					for (const Json& articulation : map->at("articulations"))
					{
						const int group = articulation.at("group").get<int>();
						const std::string groupAttributes =
							R"(" articulation-group=")" + std::to_string(group) + R"(" data-i18n-user="">)";
						if (collapsed.count(group) == 0)
						{
							const std::string name = articulation.at("name").get<std::string>();
							const std::string title = articulation.value("symbol", std::string()).empty()
								? std::string()
								: R"( title=")" + Rml::StringUtilities::EncodeRml(name) + R"(")";
							header += R"(<div class="articulation-name" articulation-type=")" +
								articulation.at("type").get<std::string>() + R"(" articulation-group=")" +
								std::to_string(group) + R"(" data-i18n-user="")" + title + ">" +
								ui::shownArticulation(articulation) + "</div>";
						}
						else if (done.insert(group).second)
						{
							header += R"(<div class="articulation-name collapsed)" + groupAttributes +
								Rml::StringUtilities::EncodeRml(
									map->at("groups").at(static_cast<size_t>(group)).get<std::string>()) +
								"</div>";
						}
					}
				}
				// Collapse All Groups, Expand All Groups and Show/Hide Sound Slots Lane (pp. 1287-1288), under the
				// names.
				header += R"(<div class="articulation-controls">)";
				for (const auto& [action, titleId, icon] : g_articulationControls)
					header += std::string(R"(<button class="articulation-control" lane-action=")") + action +
						R"(" title=")" + Rml::StringUtilities::EncodeRml(m_strings.text(titleId)) +
						R"("><svg class="icon" src="../icons/)" + icon + R"("/></button>)";
				header += "</div></div>";
				rml += header;
				headers += header;
				rml +=
					R"(<div class="controller-lane-area" lane=")" + index + R"(">)" + g_editorGridRml + g_markerLines;
				m_items.emplace_back();
				rml += articulationArea(m_items.back());
				rml += R"(</div></div><div class="controller-lane-frame"/></div>)";
				continue;
			}
			header += "</div>";
			rml += header;
			headers += header;
			rml += R"(<div class="controller-lane-area" lane=")";
			rml += index;
			rml += R"(">)";
			rml += g_editorGridRml;
			rml += g_markerLines;
			// The semitones grid the track shows (pp. 1174-1175): a line at each semitone of its range, with the value
			// beside it, under the steps; code places the lines in percent of the area's height in placeItems.
			if (lane.type == "pitchBend" && m_pitchbendGrid.value("show", false))
			{
				const engine::PitchbendGrid grid = gridOf(m_pitchbendGrid);
				rml += R"(<div class="semitone-grid">)";
				for (int s = std::min(grid.down, 0); s <= std::max(grid.up, 0); ++s)
				{
					rml += R"(<div class="semitone-line)";
					if (s == 0)
						rml += " zero";
					rml += R"(" semitone=")" + std::to_string(s) + R"("><span class="semitone-label">)" +
						(s > 0 ? "+" + std::to_string(s) : std::to_string(s)) + "</span></div>";
				}
				rml += "</div>";
			}
			m_items.push_back(items(lane));
			// The ramp whose handle is being dragged shows the bend the drag gives it so far (p. 1182).
			if (m_bendPreview && m_pressed && i == m_lane)
				for (Item& item : m_items.back())
					if (item.part == m_pressed->part && item.id == m_pressed->id)
					{
						item.bend = *m_bendPreview;
						item.dragged = true;
					}
			// An event without a value shows what it is, and in its upper left corner a triangle that opens the symbols
			// (p. 1177), for SysEx the MIDI SysEx Editor.
			const auto symbolContent = [&](const Item& item) -> std::string
			{
				if (!isSymbolLane(lane.type))
					return "/>";
				const bool dynamics = lane.type == "dynamics";
				const std::string menu = R"(menu="controller-dynamics-menu)" + m_menuSuffix + R"(")";
				return (dynamics && item.editable ? " context" + menu : std::string()) + ">" +
					(item.editable
							? R"(<svg class="icon articulation-menu-arrow" src="../icons/general-arrow-down.svg" )" +
								(dynamics ? menu
										  : R"(title=")" +
											Rml::StringUtilities::EncodeRml(
												m_strings.text("controllerLane.sysExEditor")) +
											R"(")") +
								"/>"
							: std::string()) +
					item.text + "</div>";
			};
			for (const Item& item : m_items.back())
				rml += std::string(R"(<div class=")") + (notes ? "controller-bar" : "controller-step") +
					(isSymbolLane(lane.type) ? " symbol" : "") + (item.selected ? " selected" : "") +
					(item.editable ? "" : " inactive") + (item.muted ? " muted" : "") + R"(" part=")" +
					std::to_string(item.part) + (notes ? R"(" note=")" : R"(" controller=")") +
					std::to_string(item.id) + R"(")" + symbolContent(item);
			// The line of a ramp between two controller events (pp. 1181-1182), over the steps.
			for (const Item& item : m_items.back())
				for (int segment = 0; segment < rampSegments(item); ++segment)
					rml += std::string(R"(<div class="controller-ramp)") + (item.selected ? " selected" : "") +
						(item.editable ? "" : " inactive") + R"(" controller=")" + std::to_string(item.id) + R"("/>)";
			// The handles between two controller events that double-clicking changes the curve type of (p. 1181).
			for (const Item& item : m_items.back())
				if (item.curveHandle)
					rml += std::string(R"(<div class="controller-curve-handle" curve-handle="1" part=")") +
						std::to_string(item.part) + R"(" controller=")" + std::to_string(item.id) + R"(" curve=")" +
						(item.ramp ? "ramp" : "step") + R"("/>)";
			// The selection rectangle a drag on the lane draws, and the controller event editor that opens over it
			// (p. 1187), with its smart controls' handles: the upper left corner tilts or, with Alt (Opt), compresses
			// the left part, the upper right corner the right part, the middle of the upper border scales vertically,
			// the rest of the upper border moves vertically, the lower border stretches and the middle of the right
			// border scales around the center, relatively with Alt (Opt). Code places and shows them in placeItems.
			rml += R"(<div class="controller-range"/><div class="controller-event-editor" smart-editor="1">)"
				   R"(<div class="smart-handle edge-top" smart="moveVertical"/>)"
				   R"(<div class="smart-handle edge-bottom" smart="stretch"/>)"
				   R"(<div class="smart-handle edge-right" smart="scaleAbsolute"/>)"
				   R"(<div class="smart-handle corner-left" smart="tiltLeft"/>)"
				   R"(<div class="smart-handle corner-top" smart="scaleVertical"/>)"
				   R"(<div class="smart-handle corner-right" smart="tiltRight"/>)"
				   R"(</div>)";
			rml += R"(</div></div><div class="controller-lane-frame"/></div>)";
		}
		Rml::Element* list = root->QuerySelector(".controller-lane-list");
		if (list != nullptr && rml != m_rml)
		{
			list->SetInnerRML(rml);
			m_rml = rml;
		}
		// The headers in the track list's row, when setHeaderHost gave one: the ones in the editor take no width
		// (headers-out), so that the lanes' areas span their lanes under the grid.
		setClass(root, "headers-out", static_cast<bool>(m_headerHost));
		if (Rml::Element* host = m_headerHost.get())
			if (headers != m_headersRml)
			{
				host->SetInnerRML(headers);
				m_headersRml = headers;
			}
		placeItems();
		showKeyLane();
		showValues();
		markEvents();
		// The pitch menu: the pitches with poly pressure events, and those of the poly pressure lanes.
		if (Rml::Element* menu = m_menus.size() > 5 ? m_menus[5].get() : nullptr)
		{
			std::set<int> pitches;
			for (const Lane& lane : m_lanes)
				if (lane.type == "polyPressure")
					pitches.insert(lane.number);
			for (const Part& part : m_parts)
				for (const Json& event : part.json.at("controllers"))
					if (event.at("type") == "polyPressure")
						pitches.insert(event.value("number", 0));
			std::string items;
			for (const int pitch : pitches)
				items += R"(<menuitem lane-pitch=")" + std::to_string(pitch) + R"(" data-i18n-user="">)" +
					Rml::StringUtilities::EncodeRml(engine::midi::pitchName(pitch)) + "</menuitem>";
			menu->SetInnerRML(items);
		}
		if (m_gesture != Gesture::Divider)
			placeDivider(m_view.value("lanesHeight", 0));

		// The setup menu: the presets, Add Preset, Organize Presets, and a submenu that removes one. A preset's name is
		// the user's.
		if (Rml::Element* menu = m_menus.size() > 2 ? m_menus[2].get() : nullptr)
		{
			std::string presets;
			std::string removes;
			for (const Json& preset : m_presets)
			{
				const std::string name = Rml::StringUtilities::EncodeRml(preset.value("name", std::string()));
				presets.append(R"(<menuitem lane-preset=")")
					.append(name)
					.append(R"(" data-i18n-user="">)")
					.append(name)
					.append("</menuitem>");
				removes.append(R"(<menuitem remove-preset=")")
					.append(name)
					.append(R"(" data-i18n-user="">)")
					.append(name)
					.append("</menuitem>");
			}
			std::string curveItems;
			for (const auto& [value, id] :
				{std::pair{"step", "controllerLane.step"}, std::pair{"ramp", "controllerLane.ramp"}})
			{
				curveItems.append(R"(<menuitem type="toggle" lane-curve=")")
					.append(value)
					.append(m_newControllerEvents == value ? R"(" checked>)" : R"(">)")
					.append(Rml::StringUtilities::EncodeRml(m_strings.text(id)))
					.append("</menuitem>");
			}
			const std::string items = presets + (presets.empty() ? "" : "<menuseparator/>") +
				actionItem(m_strings, "addPreset", "controllerLane.addPreset") +
				(removes.empty() ? "" : actionItem(m_strings, "organizePresets", "controllerLane.organizePresets")) +
				R"(<menuitem id="controller-new-events" lane-curve-menu="1">)" +
				Rml::StringUtilities::EncodeRml(m_strings.text("controllerLane.newEvents")) + "<menu>" + curveItems +
				"</menu></menuitem>" +
				R"(<menuitem id="controller-available" onclick="gnubase.ui.command{command = 'midi.controllerSetup'}">)" +
				Rml::StringUtilities::EncodeRml(m_strings.text("controllerLane.setupControllers")) + "</menuitem>" +
				actionItem(m_strings, "setupDynamics", "controllerLane.setupDynamics") +
				(removes.empty() ? ""
								 : R"(<menuitem id="controller-remove-preset">)" +
							Rml::StringUtilities::EncodeRml(m_strings.text("controllerLane.removePreset")) + "<menu>" +
							removes + "</menu></menuitem>");
			if (menu->GetInnerRML() != items)
				menu->SetInnerRML(items);
		}
		if (Rml::Context* context = root->GetContext())
			context->RequestNextUpdate(0);
	}

	void ControllerLanes::markEvents()
	{
		// A poly pressure item stands for every pitch's lane (menuItem), the others for one number.
		std::set<std::pair<std::string, int>> used;
		for (const Part& part : m_parts)
			for (const Json& event : part.json.at("controllers"))
			{
				const std::string type = event.at("type").get<std::string>();
				used.emplace(type, lanePerNumber(type) && type != "polyPressure" ? event.value("number", 0) : 0);
			}
		// Whether an item of the menu has events, marking it and the submenus' items on the way.
		const std::function<bool(Rml::Element&)> mark = [&](Rml::Element& menu)
		{
			bool any = false;
			for (int i = 0; i < menu.GetNumChildren(); ++i)
			{
				Rml::Element* item = menu.GetChild(i);
				if (item->GetTagName() != "menuitem")
					continue;
				bool has = false;
				if (item->HasAttribute("lane-type"))
					has = used.count({attribute(*item, "lane-type"), std::stoi(attribute(*item, "lane-number"))}) != 0;
				else
					for (int j = 0; j < item->GetNumChildren(); ++j)
						if (Rml::Element* submenu = item->GetChild(j); submenu->GetTagName() == "menu")
							has = mark(*submenu);
				setClass(item, "has-events", has);
				any = any || has;
			}
			return any;
		};
		for (const size_t index : {size_t{0}, size_t{1}, size_t{3}})
			if (Rml::Element* menu = index < m_menus.size() ? m_menus[index].get() : nullptr)
				mark(*menu);
	}

	std::string ControllerLanes::valueAt(size_t lane, int64_t cursor) const
	{
		const Item* found = nullptr;
		for (const Item& item : m_items.at(lane))
		{
			const Part& part = m_parts.at(m_partIndex.at(item.part));
			// A muted controller event plays nothing: the value before it is the one at the cursor (#2454).
			if (item.muted)
				continue;
			if (part.start <= cursor && cursor < part.end && item.start <= cursor &&
				(found == nullptr || item.start >= found->start))
				found = &item;
		}
		if (found == nullptr)
			return {};
		const std::string& type = m_lanes.at(lane).type;
		const double value = found->value;
		if (isSymbolLane(type))
			return type == "dynamics" ? found->text : std::string(); // a SysEx message doesn't last
		if (type == "probability" || type == "velocityVariance")
			return std::to_string(std::lround(fieldValue(type, value) * 100.0)) + "%";
		if (type == "velocity" || type == "offVelocity" || type == "program")
			return std::to_string(std::lround(value * 127.0));
		if (type == "pitchBend")
			return std::to_string(pitchBendValueMidi1(value));
		if (type == "registered" || type == "assignable")
			return std::to_string(parameterValueMidi1(value));
		return std::to_string(controllerValueMidi1(value));
	}

	void ControllerLanes::showValues()
	{
		const int64_t cursor = m_time.tempo.toTicks(m_cursor, m_time.sampleRate);
		for (Rml::Element* holder : {m_root.get(), m_headerHost.get()})
		{
			if (holder == nullptr)
				continue;
			Rml::ElementList values;
			holder->QuerySelectorAll(values, ".controller-lane-value");
			for (Rml::Element* shown : values)
			{
				const size_t lane = idAttribute(*shown->GetParentNode(), "lane");
				const std::string text = lane < m_lanes.size() && lane < m_items.size() ? valueAt(lane, cursor) : "";
				if (shown->GetInnerRML() != text)
					widgets::showText(*shown, text);
			}
		}
	}

	void ControllerLanes::placeDivider(int height)
	{
		Rml::Element* root = m_root.get();
		Rml::Element* list = root != nullptr ? root->QuerySelector(".controller-lane-list") : nullptr;
		if (list == nullptr)
			return;
		// .sized lifts the stylesheet's maximum height; .lanes-sized on the editor lets the list take the room it asks
		// for.
		m_placed = height;
		setClass(list, "sized", height > 0);
		setClass(root->GetParentNode(), "lanes-sized", height > 0);
		if (height > 0)
			list->SetProperty(Rml::PropertyId::Height, dp(height));
		else
			list->RemoveProperty(Rml::PropertyId::Height);
	}

	void ControllerLanes::setMarkers(std::vector<int64_t> ticks)
	{
		if (ticks == m_markers)
			return;
		m_markers = std::move(ticks);
		placeItems();
	}

	void ControllerLanes::setRange(int64_t from, int64_t to, const time::TempoMap* tempo)
	{
		m_tempo = tempo;
		m_from = from;
		m_to = std::max(to, from + 1);
		placeItems();
	}

	void ControllerLanes::placeCursor()
	{
		Rml::Element* cursor = m_root ? m_root->QuerySelector(".project-cursor") : nullptr;
		if (cursor == nullptr)
			return;
		const double at = axisFraction(static_cast<double>(cursorTicks()), m_from, m_to, m_tempo);
		setClass(cursor, "off", at < 0.0 || at > 1.0);
		cursor->SetProperty(Rml::PropertyId::Left, percent(at * 100.0));
	}

	// The marker lines across a lane, after the grid's lines there (#2727, #2895): a line in the area's layer for each
	// of m_markers, in percent of its width as the items are.
	void ControllerLanes::placeMarkers(Rml::Element& area) const
	{
		if (Rml::Element* grid = area.QuerySelector(".editor-grid"))
			placeEditorGrid(*grid, m_gridLines, m_from, m_to, m_tempo);
		Rml::Element* layer = area.QuerySelector(".lane-marker-lines");
		if (layer == nullptr)
			return;
		const auto wanted = static_cast<int>(m_markers.size());
		while (layer->GetNumChildren() < wanted)
		{
			Rml::ElementPtr line = layer->GetOwnerDocument()->CreateElement("div");
			line->SetClassNames("lane-marker-line");
			layer->AppendChild(std::move(line));
		}
		while (layer->GetNumChildren() > wanted)
			layer->RemoveChild(layer->GetChild(layer->GetNumChildren() - 1));
		for (int i = 0; i < wanted; ++i)
		{
			const double left =
				axisFraction(static_cast<double>(m_markers[static_cast<size_t>(i)]), m_from, m_to, m_tempo);
			setClass(layer->GetChild(i), "off", left < 0.0 || left > 1.0);
			layer->GetChild(i)->SetProperty(Rml::PropertyId::Left, percent(left * 100.0));
		}
	}

	void ControllerLanes::placeItems()
	{
		placeCursor();
		Rml::Element* list = m_root.get() != nullptr ? m_root.get()->QuerySelector(".controller-lane-list") : nullptr;
		const auto at = [this](int64_t ticks)
		{ return axisFraction(static_cast<double>(ticks), m_from, m_to, m_tempo); };
		for (size_t i = 0; list != nullptr && i < m_items.size(); ++i)
		{
			Rml::Element* area = list->QuerySelector(".controller-lane-area[lane=\"" + std::to_string(i) + "\"]");
			if (area != nullptr)
				placeMarkers(*area);
			if (area != nullptr && i < m_lanes.size() && m_lanes[i].type == "articulations")
			{
				// The items row by row, from the start to the end; a reset has the width its style gives it (p. 1290).
				size_t next = 0;
				for (int row = overlays(*area); row < area->GetNumChildren(); ++row)
					for (int child = 0; child < area->GetChild(row)->GetNumChildren() && next < m_items[i].size();
						++child, ++next)
					{
						const Item& item = m_items[i][next];
						Rml::Element* element = area->GetChild(row)->GetChild(child);
						const double left = at(item.start) * 100.0;
						const double width = (at(item.end) - at(item.start)) * 100.0;
						element->SetProperty(Rml::PropertyId::Left, percent(left));
						// Kept elements (render) lose a width they no longer have (#1498). A slot that loses its color
						// loses its class .light or .dark too: the RML changes and its elements are new.
						if (item.end > item.start)
							element->SetProperty(Rml::PropertyId::Width, percent(width));
						else
							element->RemoveProperty(Rml::PropertyId::Width);
						if (!item.color.empty())
							element->SetProperty("background-color", item.color); // the slot's color, user data
					}
				continue;
			}
			// The marker lines (#2727) and the semitones grid (#737) are the area's first children, before the bars and
			// steps.
			const int gridSkip = area != nullptr ? overlays(*area) : 0;
			for (int child = 0; area != nullptr && child + gridSkip < area->GetNumChildren() &&
				static_cast<size_t>(child) < m_items[i].size();
				++child)
			{
				const Item& item = m_items[i][static_cast<size_t>(child)];
				Rml::Element* element = area->GetChild(child + gridSkip);
				const double left = at(item.start) * 100.0;
				const double width = (at(item.end) - at(item.start)) * 100.0;
				element->SetProperty(Rml::PropertyId::Left, percent(left));
				if (item.end > item.start)
					element->SetProperty(Rml::PropertyId::Width, percent(width));
				else
					element->RemoveProperty(Rml::PropertyId::Width);
				element->SetProperty(Rml::PropertyId::Height, percent(std::clamp(item.value, 0.0, 1.0) * 100.0));
			}
			// The lines of the lane's ramps (pp. 1181-1182), after its steps: a line from the event before to the
			// event, rotated to its slope.
			if (area != nullptr && area->GetClientWidth() > 0.0f && area->GetClientHeight() > 0.0f)
			{
				int child = gridSkip + static_cast<int>(m_items[i].size());
				const double width = area->GetClientWidth();
				const double height = area->GetClientHeight();
				for (const Item& item : m_items[i])
				{
					// A bent ramp is a polyline of straight pieces along the curve.
					const int pieces = rampSegments(item);
					for (int piece = 0; piece < pieces; ++piece)
					{
						Rml::Element* line = area->GetChild(child++);
						if (line == nullptr)
							break;
						const double from = static_cast<double>(piece) / pieces;
						const double to = static_cast<double>(piece + 1) / pieces;
						const double valueFrom = rampAt(item, from);
						const double left = (at(item.rampFrom) + ((at(item.start) - at(item.rampFrom)) * from)) * 100.0;
						const double dx = (at(item.start) - at(item.rampFrom)) * width * (to - from);
						const double dy = (rampAt(item, to) - valueFrom) * height;
						line->SetProperty(Rml::PropertyId::Left, percent(left));
						line->SetProperty(Rml::PropertyId::Bottom, percent(valueFrom * 100.0));
						line->SetProperty(Rml::PropertyId::Width, pixels(std::hypot(dx, dy)));
						const double angle = -std::atan2(dy, dx) * 180.0 / g_pi;
						line->SetProperty("transform", "rotate(" + std::to_string(angle) + "deg)");
					}
				}
			}
			// The handles between two controller events (p. 1181), after the ramp lines: halfway between the events in
			// time and value.
			if (area != nullptr)
			{
				int ramps = 0;
				for (const Item& item : m_items[i])
					ramps += rampSegments(item);
				int child = gridSkip + static_cast<int>(m_items[i].size()) + ramps;
				for (const Item& item : m_items[i])
				{
					if (!item.curveHandle)
						continue;
					Rml::Element* handle = area->GetChild(child++);
					if (handle == nullptr)
						break;
					const double left = (at(item.curveFrom) + at(item.start)) * 50.0;
					// On the curve, where a ramp's handle bends it from (p. 1182).
					const double value = item.ramp ? rampAt(item, 0.5) : (item.curveFromValue + item.value) / 2.0;
					handle->SetProperty(Rml::PropertyId::Left, percent(left));
					handle->SetProperty(Rml::PropertyId::Bottom, percent(std::clamp(value, 0.0, 1.0) * 100.0));
				}
			}
			// The selection rectangle being dragged and the controller event editor, where they are on this lane.
			const auto place = [&at](Rml::Element* element, const Rectangle& rect, const char* shownClass)
			{
				if (element == nullptr)
					return;
				setClass(element, shownClass, true);
				element->SetProperty(Rml::PropertyId::Left, percent(at(rect.from) * 100.0));
				element->SetProperty(Rml::PropertyId::Width, percent((at(rect.to) - at(rect.from)) * 100.0));
				element->SetProperty(Rml::PropertyId::Top, percent((1.0 - rect.valueTo) * 100.0));
				element->SetProperty(Rml::PropertyId::Height, percent((rect.valueTo - rect.valueFrom) * 100.0));
			};
			if (Rml::Element* laneArea =
					list->QuerySelector(".controller-lane-area[lane=\"" + std::to_string(i) + "\"]"))
			{
				// The semitones grid's lines at their semitones' heights (pp. 1174-1175), in percent of the area.
				if (const Rml::Element* semitones = laneArea->QuerySelector(".semitone-grid"))
				{
					const engine::PitchbendGrid grid = gridOf(m_pitchbendGrid);
					for (int child = 0; child < semitones->GetNumChildren(); ++child)
					{
						Rml::Element* line = semitones->GetChild(child);
						const int semitone = line->GetAttribute<int>("semitone", 0);
						const double value = engine::midi::pitchbendValueAtSemitone(grid, semitone);
						line->SetProperty(Rml::PropertyId::Top, percent((1.0 - value) * 100.0));
					}
				}
				if (m_range && m_range->first == i)
					place(laneArea->QuerySelector(".controller-range"), m_range->second, "shown");
				else
					setClass(laneArea->QuerySelector(".controller-range"), "shown", false);
				if (m_editor && m_editor->first == i)
					place(laneArea->QuerySelector(".controller-event-editor"), m_editor->second, "open");
				else
					setClass(laneArea->QuerySelector(".controller-event-editor"), "open", false);
			}
		}
	}

	std::optional<size_t> ControllerLanes::laneAt(Rml::Element* target) const
	{
		const Rml::Element* area = withAttribute(target, "lane", m_root.get());
		if (area == nullptr || !area->IsClassSet("controller-lane-area"))
			return std::nullopt;
		const auto lane = static_cast<size_t>(std::stoul(attribute(*area, "lane")));
		return lane < m_lanes.size() ? std::optional<size_t>(lane) : std::nullopt;
	}

	std::pair<double, double> ControllerLanes::at(const Rml::Event& event, size_t lane) const
	{
		Rml::Element* area =
			m_root.get()->QuerySelector(".controller-lane-area[lane=\"" + std::to_string(lane) + "\"]");
		if (area == nullptr)
			return {0.0, 0.0};
		const Rml::Vector2f origin = area->GetAbsoluteOffset(Rml::BoxArea::Border);
		const Rml::Vector2f size = area->GetBox().GetSize(Rml::BoxArea::Border);
		const float x = (event.GetParameter("mouse_x", 0.0F) - origin.x) / std::max(size.x, 1.0F);
		// The bottom row of pixels is 0, the top one 1.
		const float y = (event.GetParameter("mouse_y", 0.0F) - origin.y) / std::max(size.y - 1.0F, 1.0F);
		return {axisTicks(static_cast<double>(x), m_from, m_to, m_tempo),
			std::clamp(1.0 - static_cast<double>(y), 0.0, 1.0)};
	}

	int64_t ControllerLanes::grid() const
	{
		return m_grid;
	}

	int64_t ControllerLanes::snap(double ticks, bool off) const
	{
		if (off)
			return std::llround(ticks);
		return nearestGridLine(m_time.signatures, ticks, grid());
	}

	int64_t ControllerLanes::cell(double ticks, int64_t step) const
	{
		return gridLineBefore(m_time.signatures, ticks, step);
	}

	int64_t ControllerLanes::lengthQuantize() const
	{
		const std::string length = m_view.value("lengthQuantize", std::string("link"));
		if (length == "link")
			return grid();
		return engine::midi::noteValueFromString(length).value_or(engine::midi::NoteValue{}).ticks();
	}

	const ControllerLanes::Part* ControllerLanes::partAt(int64_t ticks, const Json* map) const
	{
		const Part* found = nullptr;
		for (const Part& part : m_parts)
			if (part.editable && ticks >= part.start && ticks < part.end &&
				(map == nullptr || part.map == map->at("id")) &&
				(found == nullptr || Json(part.id) == m_view.at("activePart")))
				found = &part;
		return found;
	}

	Json ControllerLanes::laneSpec(const Lane& lane)
	{
		return {{"type", lane.type}, {"number", lane.number}};
	}

	Json ControllerLanes::noteChange(const Lane& lane, uint64_t note, double value)
	{
		static const std::map<std::string, const char*> fields = {{"velocity", "velocity"},
			{"offVelocity", "releaseVelocity"}, {"probability", "probability"},
			{"velocityVariance", "velocityVariance"}};
		return {{"id", note}, {fields.at(lane.type), fieldValue(lane.type, std::clamp(value, 0.0, 1.0))}};
	}

	Json ControllerLanes::controllerChange(const Lane& lane, uint64_t controller, double value)
	{
		value = std::clamp(value, 0.0, 1.0);
		if (lane.type == "program")
			return {{"id", controller}, {"number", std::lround(value * 127.0)}};
		return {{"id", controller}, {"value", value}};
	}

	void ControllerLanes::edit(const std::string& description, Json commands)
	{
		if (commands.empty())
			return;
		// Keep a lone command on its own: a one-command transaction would count even an unchanged edit as a change.
		// Callers name transactions as the engine names the gesture's lone command, for any number of parts (#2106).
		if (commands.size() == 1)
			m_binding.send(commands[0].at("command").get<std::string>(), commands[0].at("parameters"));
		else
			m_binding.send("history.transaction", {{"description", description}, {"commands", std::move(commands)}});
	}

	void ControllerLanes::setView(Json parameters)
	{
		parameters["editor"] = m_name;
		m_binding.send("editor.set", std::move(parameters));
	}

	void ControllerLanes::setLanes(const std::vector<Lane>& lanes)
	{
		Json json = Json::array();
		for (const Lane& lane : lanes)
			json.push_back(laneSpec(lane));
		setView({{"lanes", json}, {"showLanes", true}});
	}

	void ControllerLanes::ProcessEvent(Rml::Event& event)
	{
		Rml::Element* target = event.GetTargetElement();
		if (target == nullptr)
			return;
		if (event.GetCurrentElement() == m_dialog.get())
		{
			dialogEvent(event);
			return;
		}
		for (const Rml::ObserverPtr<Rml::Element>& menu : m_menus)
			if (event.GetCurrentElement() == menu.get())
			{
				Rml::Element* item = target;
				while (item != nullptr && item != menu.get() && item->GetTagName() != "menuitem")
					item = item->GetParentNode();
				if (item != nullptr && item != menu.get())
					menuItem(*menu.get(), *item);
				return;
			}
		if (event.GetId() == Rml::EventId::Mousedown && event.GetCurrentElement() == m_listened.get())
		{
			// A left press anywhere in the window while a gesture goes on, also in another document such as a floating
			// panel (#864): the gesture's mouseup never came, as when the mouse went up outside the window. It ends
			// without its effect before anything hears the press.
			if (event.GetParameter("button", 0) == 0)
				cancel();
			return;
		}
		if (m_view.empty())
		{
			cancel();
			return;
		}
		switch (event.GetId())
		{
		case Rml::EventId::Mousedown:
			if (const Rml::Element* button = withAttribute(target, "lane-menu", m_root.get()))
			{
				m_menuLane = static_cast<size_t>(std::stoul(attribute(*button, "lane-menu")));
				focusLane(m_menuLane);
			}
			else if (event.GetParameter("button", 0) == 1)
			{
				// A right click below a lane's name opens that lane's context menu (p. 1261), which the document's
				// popup behavior shows; its Remove This Lane takes the lane the click was in. On a direction of the
				// Articulations lane it opens the direction's event pop-up menu (p. 1290).
				if (const Rml::Element* lane = withAttribute(target, "lane", m_root.get()))
					m_menuLane = static_cast<size_t>(std::stoul(attribute(*lane, "lane")));
				const bool symbols = m_menuLane && *m_menuLane < m_lanes.size() &&
					(m_lanes[*m_menuLane].type == "articulations" || m_lanes[*m_menuLane].type == "dynamics");
				directionMenu(symbols ? withAttribute(target, "controller", m_root.get()) : nullptr);
			}
			else if (event.GetParameter("button", 0) == 0)
			{
				// First, as a pressed button in a lane's header brings the keyboard focus into the lanes too.
				if (const Rml::Element* lane = withAttribute(target, "lane", m_root.get()))
					focusLane(static_cast<size_t>(std::stoul(attribute(*lane, "lane"))));
				else
					focusLane(std::nullopt);
				// The arrow in a direction's or dynamics event's upper left corner opens its event pop-up menu (pp.
				// 1177, 1290), whose button it is: the press neither selects nor edits. A SysEx event's opens its
				// editor.
				if (target->IsClassSet("articulation-menu-arrow"))
				{
					const Rml::Element& owner = *target->GetParentNode();
					directionMenu(&owner);
					if (const std::optional<size_t> lane = laneAt(target); lane && m_lanes[*lane].type == "sysEx")
						for (const Item& each : items(m_lanes[*lane]))
							if (each.part == idAttribute(owner, "part") && each.id == idAttribute(owner, "controller"))
								openEventDialog("sysex-editor.rml",
									{{"part", std::to_string(each.part)}, {"controller", std::to_string(each.id)},
										{"data", each.text}});
					break;
				}
				// The controls on the Articulations lane (pp. 1287-1288), and on a pitchbend lane Snap Pitchbend
				// Events and Set up Grid (pp. 1174-1175).
				if (const Rml::Element* control = withAttribute(target, "lane-action", m_root.get()))
				{
					const std::string controlAction = attribute(*control, "lane-action");
					if (controlAction == "snapPitchbend")
						toggleSnap();
					else if (controlAction == "setupGrid")
						openGridDialog();
					else if (controlAction == "setupDynamics")
						openDynamicsSetup();
					else if (controlAction == "mapDynamics" && m_gridTrack != 0)
						m_binding.send("track.set",
							{{"track", m_gridTrack}, {"dynamicsMapping", {{"active", !m_dynamicsActive}}}});
					else
						articulationControl(controlAction);
					break;
				}
				// A click on an articulation's name collapses its group, on a collapsed group's name expands it.
				if (const Rml::Element* name = withAttribute(target, "articulation-group", m_root.get());
					name != nullptr && name->IsClassSet("articulation-name"))
				{
					std::set<int> groups = collapsedGroups();
					const int group = std::stoi(attribute(*name, "articulation-group"));
					if (groups.erase(group) == 0)
						groups.insert(group);
					setCollapsedGroups(groups);
					break;
				}
				press(event);
			}
			break;
		case Rml::EventId::Focus:
		case Rml::EventId::Blur:
			// The lane keeps the keys for when the lanes' root gets the keyboard focus back, as from a menu, whose
			// items act on it (KeyEditor::cutSelected). RmlUi changes the focus only after both events.
			if (target == m_root.get())
			{
				m_focused = event.GetId() == Rml::EventId::Focus;
				showKeyLane();
			}
			break;
		case Rml::EventId::Dblclick:
			if (const Rml::Element* handle = withAttribute(target, "curve-handle", m_root.get()))
			{
				// The handle between two controller events toggles the later one's curve type (p. 1181).
				const uint64_t part = idAttribute(*handle, "part");
				const uint64_t controller = idAttribute(*handle, "controller");
				const std::string curve = attribute(*handle, "curve") == "ramp" ? "step" : "ramp";
				edit(m_strings.text("undo.changeControllers"),
					Json::array({{{"command", "controller.set"},
						{"parameters",
							{{"part", part},
								{"controllers", Json::array({{{"id", controller}, {"curve", curve}}})}}}}}));
			}
			break;
		case Rml::EventId::Mousescroll:
			// The wheel over a dynamics event goes through the list of symbols (p. 1178), and doesn't scroll the lanes.
			if (const std::optional<Item> dynamics = dynamicsAt(target))
				if (const float lines = wheelLines(event); lines != 0.0F)
				{
					moveDynamics(*dynamics, lines < 0.0F ? 1 : -1);
					event.StopPropagation();
				}
			break;
		// Only the divider and a ramp's handle have `drag` (controllerlanes.rcss): their drag events bubble to the
		// lanes' root also while the mouse is outside the lanes, where no mousemove reaches it. The same point twice,
		// as within the lanes, changes nothing.
		case Rml::EventId::Mousemove:
		case Rml::EventId::Drag:
			drag(event);
			break;
		case Rml::EventId::Mouseup:
			if (event.GetParameter("button", 0) == 0)
				release(event);
			break;
		default:
			break;
		}
	}

	void ControllerLanes::menuItem(Rml::Element& menu, Rml::Element& item)
	{
		std::vector<Lane> lanes = m_lanes;
		const bool laneMenu = &menu == m_menus[0].get();
		if (item.HasAttribute("lane-type"))
		{
			Lane lane{attribute(item, "lane-type"), std::stoi(attribute(item, "lane-number"))};
			// A poly pressure lane takes the pitch of the first selected note (p. 1179).
			if (lane.type == "polyPressure")
				lane.number = selectedPitch().value_or(60);
			if (laneMenu && m_menuLane && *m_menuLane < lanes.size())
				lanes[*m_menuLane] = lane;
			else
				lanes.push_back(lane);
			setLanes(lanes);
			return;
		}
		// A poly pressure lane's pitch menu (p. 1180) shows that pitch's events on the lane.
		if (item.HasAttribute("lane-pitch"))
		{
			if (m_menuLane && *m_menuLane < lanes.size() && lanes[*m_menuLane].type == "polyPressure")
			{
				lanes[*m_menuLane].number = std::stoi(attribute(item, "lane-pitch"));
				setLanes(lanes);
			}
			return;
		}
		// The symbol chosen for a dynamics event (p. 1177), which the other selected ones move along with.
		if (item.HasAttribute("lane-dynamics") && m_menuDirection)
		{
			const auto [part, controller] = *m_menuDirection;
			for (const Item& each : items({"dynamics", 0}))
				if (each.part == part && each.id == controller)
					moveDynamics(each,
						std::stoi(attribute(item, "lane-dynamics")) -
							static_cast<int>(engine::midi::dynamicsFromName(each.text).value_or(0)));
			return;
		}
		if (item.HasAttribute("lane-preset"))
		{
			for (const Json& preset : m_presets)
				if (preset.value("name", std::string()) == attribute(item, "lane-preset"))
				{
					lanes.clear();
					for (const Json& lane : preset.at("lanes"))
						lanes.push_back({lane.at("type").get<std::string>(), lane.value("number", 0)});
					setLanes(lanes);
				}
			return;
		}
		if (item.HasAttribute("remove-preset"))
		{
			Json presets = Json::array();
			for (const Json& preset : m_presets)
				if (preset.value("name", std::string()) != attribute(item, "remove-preset"))
					presets.push_back(preset);
			m_binding.send("settings.set", {{"key", "ui.controllerLanePresets"}, {"value", presets}});
			return;
		}
		if (item.HasAttribute("lane-curve"))
		{
			// Type of New Controller Events (p. 1159): new controller events take it, in the engine's controller.add.
			m_newControllerEvents = attribute(item, "lane-curve");
			m_binding.send("settings.set", {{"key", "midi.newControllerEvents"}, {"value", m_newControllerEvents}});
			return;
		}
		const std::string action = attribute(item, "lane-action");
		if (action == "velocityOnly")
		{
			setLanes({{"velocity", 0}});
		}
		else if (action == "toggle")
		{
			setView({{"showLanes", !m_view.value("showLanes", true)}});
		}
		else if (action == "addPreset" || action == "organizePresets")
		{
			openPresetDialog(action == "addPreset" ? "controller-lane-preset.rml" : "zoom-presets.rml");
		}
		else if (action == "setupDynamics")
		{
			openDynamicsSetup();
		}
		else if (action == "showUsed")
		{
			// Every lane that has controller events, after the lanes shown (p. 1162). Directions (#175) and text,
			// lyrics and SMF events (#719) have no controller lane.
			for (const Part& part : m_parts)
				for (const Json& event : part.json.at("controllers"))
				{
					const std::string type = event.at("type").get<std::string>();
					if (type == "articulation" || type == "text" || type == "lyrics" || type == "smf")
						continue;
					const Lane lane{type, lanePerNumber(type) ? event.value("number", 0) : 0};
					if (std::none_of(lanes.begin(), lanes.end(),
							[&](const Lane& each) { return each.type == lane.type && each.number == lane.number; }))
						lanes.push_back(lane);
				}
			setLanes(lanes);
		}
		else if (action == "reset" && m_menuDirection)
		{
			// Reset (p. 1290): the direction ends its group's directions instead, or is a direction again.
			const auto [pressed, direction] = *m_menuDirection;
			if (const Json* part = partJson(pressed))
				for (const Json& event : part->at("controllers"))
					if (event.at("id") == direction)
					{
						const Json change = {{"id", event.at("id")}, {"reset", !event.value("reset", false)}};
						edit(m_strings.text("undo.reset"),
							Json::array({{{"command", "controller.set"},
								{"parameters", {{"part", part->at("id")}, {"controllers", Json::array({change})}}}}}));
					}
		}
		// The lane menu and a lane's context menu act on the lane their menu opened for.
		const bool oneLane = laneMenu || (m_menus.size() > 3 && &menu == m_menus[3].get());
		if (!oneLane || !m_menuLane || *m_menuLane >= m_lanes.size())
			return;
		const Lane lane = m_lanes[*m_menuLane];
		if (action == "remove")
		{
			lanes.erase(lanes.begin() + static_cast<std::ptrdiff_t>(*m_menuLane));
			Json json = Json::array();
			for (const Lane& each : lanes)
				json.push_back(laneSpec(each));
			setView({{"lanes", json}});
		}
		else if (action == "cut")
		{
			cutSelected();
		}
		else if (action == "copy")
		{
			copySelected();
		}
		else if (action == "paste" || action == "pasteAtOrigin")
		{
			pasteOn(lane, action == "pasteAtOrigin");
		}
		else if (action == "selectAll")
		{
			Json selection = Json::array();
			const bool notes = isNoteLane(lane.type);
			for (const Item& each : items(lane))
				if (each.editable)
					selection.push_back({{"part", each.part}, {notes ? "note" : "controller", each.id}});
			setView({{notes ? "selection" : "controllerSelection", selection}});
		}
		else if (action == "applyProbability" || action == "applyVariance" || action == "resetProbability" ||
			action == "resetVariance")
		{
			// The selected notes, or all of the editable parts' (pp. 1171, 1173).
			const bool probability = action == "applyProbability" || action == "resetProbability";
			const bool selected = !m_view.value("selection", Json::array()).empty();
			Json commands = Json::array();
			for (const Part& part : m_parts)
			{
				if (!part.editable)
					continue;
				Json notes = Json::array();
				for (const Json& note : part.json.at("notes"))
					if (!selected || noteSelected(part.id, note.at("id").get<uint64_t>()))
						notes.push_back(note.at("id"));
				if (notes.empty())
					continue;
				if (action.rfind("apply", 0) == 0)
				{
					commands.push_back({{"command", "note.apply"},
						{"parameters",
							{{"part", part.id}, {"notes", notes},
								{"what", probability ? "probability" : "velocityVariance"}}}});
				}
				else
				{
					Json changes = Json::array();
					for (const Json& id : notes)
						changes.push_back(
							{{"id", id}, {probability ? "probability" : "velocityVariance", probability ? 1.0 : 0.0}});
					commands.push_back(
						{{"command", "note.set"}, {"parameters", {{"part", part.id}, {"notes", changes}}}});
				}
			}
			edit(m_strings.text(action.rfind("apply", 0) == 0 ? "undo.applyNoteModifiers" : "undo.changeNotes"),
				std::move(commands));
		}
	}

	const ControllerLanes::Lane* ControllerLanes::keyLane() const
	{
		if (!m_keyLane || *m_keyLane >= m_lanes.size())
			return nullptr;
		const Lane& lane = m_lanes[*m_keyLane];
		return isNoteLane(lane.type) ? nullptr : &lane;
	}

	const ControllerLanes::Lane* ControllerLanes::pasteLane() const
	{
		const Lane* lane = keyLane();
		return lane == nullptr || lane->type == "articulations" ? nullptr : lane;
	}

	// Cut and Copy (p. 1160): the selected controller events of every part go on the lane clipboard in one command, so
	// that a paste brings back all of them. Copy changes nothing in the project, so it goes on its own; cut is one
	// undo step however many parts.
	Json ControllerLanes::selectedCopies() const
	{
		std::map<uint64_t, Json> perPart;
		for (const auto& [part, controller] : m_controllerSelection)
			perPart[part].push_back(controller);
		Json copies = Json::array();
		for (const auto& [part, controllers] : perPart)
			copies.push_back({{"part", part}, {"controllers", controllers}});
		return copies;
	}

	void ControllerLanes::cutSelected()
	{
		if (hasSelection())
			edit(m_strings.text("undo.cut"),
				Json::array({{{"command", "controller.cut"}, {"parameters", {{"copies", selectedCopies()}}}}}));
	}

	void ControllerLanes::copySelected()
	{
		if (hasSelection())
			m_binding.send("controller.copy", {{"copies", selectedCopies()}});
	}

	bool ControllerLanes::canRemove() const
	{
		return controllerLaneFocused() ? hasSelection() : laneFocused() && !articulationRemovals().empty();
	}

	void ControllerLanes::removeSelected()
	{
		if (!laneFocused())
			return;
		Json commands = Json::array();
		if (controllerLaneFocused())
			for (const Json& each : selectedCopies())
				commands.push_back({{"command", "controller.remove"}, {"parameters", each}});
		else
			commands = articulationRemovals();
		const bool changesNotes = std::any_of(
			commands.begin(), commands.end(), [](const Json& each) { return each.at("command") == "note.set"; });
		edit(m_strings.text(changesNotes ? "undo.changeNotes" : "undo.removeControllers"), std::move(commands));
	}

	void ControllerLanes::paste()
	{
		if (const Lane* lane = pasteLane(); lane != nullptr && canPaste())
			pasteOn(*lane, false);
	}

	// Paste and Paste at Origin on a lane (p. 1160): at the project cursor, in the part there, or where the clipboard's
	// events were. Only into the part the editor edits at the cursor: without one the engine would take another
	// track's. The engine names the undo step Paste.
	void ControllerLanes::pasteOn(const Lane& lane, bool origin)
	{
		if (const Part* part = partAt(cursorTicks()))
			m_binding.send("controller.paste", {{"part", part->id}, {"lane", laneSpec(lane)}, {"origin", origin}});
	}

	Rml::ElementDocument* ControllerLanes::loadDialog(const char* file) const
	{
		const Rml::Element* root = m_root.get();
		if (root == nullptr || root->GetContext() == nullptr)
			return nullptr;
		const std::string path =
			std::filesystem::u8path(root->GetOwnerDocument()->GetSourceURL()).replace_filename(file).generic_u8string();
		Rml::ElementDocument* dialog = root->GetContext()->LoadDocument(path);
		if (dialog == nullptr)
			logging::warning("The controller lanes can't open the dialog {}", path);
		return dialog;
	}

	void ControllerLanes::openEventDialog(
		const char* file, const std::vector<std::pair<std::string, std::string>>& attributes)
	{
		Rml::ElementDocument* dialog = loadDialog(file);
		if (dialog == nullptr)
			return;
		for (const auto& [name, value] : attributes)
			dialog->SetAttribute(name, value);
		dialog->Show(Rml::ModalFlag::Modal);
		m_eventDialog = dialog->GetObserverPtr();
	}

	void ControllerLanes::openDynamicsSetup()
	{
		if (m_gridTrack != 0)
			openEventDialog("dynamics-mapping.rml", {{"track", std::to_string(m_gridTrack)}});
	}

	// Add Preset (p. 1166): the dialog names the lanes shown as a preset. Organize Presets (#737): the dialog the
	// zoom presets share, a row per preset with its name to edit and a button that deletes it.
	void ControllerLanes::openPresetDialog(const char* file)
	{
		Rml::ElementDocument* dialog = m_dialog ? nullptr : loadDialog(file);
		if (dialog == nullptr)
			return;
		if (Rml::Element* list = dialog->GetElementById("zoom-presets-list"))
		{
			m_organized = m_presets;
			list->SetInnerRML(presetdialog::rows(m_organized, m_strings.text("common.delete")));
		}
		dialog->AddEventListener(Rml::EventId::Click, this);
		dialog->Show(Rml::ModalFlag::Modal);
		m_dialog = dialog->GetObserverPtr();
	}

	// Snap Pitchbend Events (p. 1174): the track's snap goes with track.set, which also activates Show Semitones
	// Grid when it activates the snap, unless the same command says otherwise.
	void ControllerLanes::toggleSnap()
	{
		if (m_gridTrack == 0)
			return;
		m_binding.send("track.set",
			{{"track", m_gridTrack}, {"pitchbendGrid", {{"snap", !m_pitchbendGrid.value("snap", false)}}}});
	}

	// Set up Grid (p. 1175): the Grid Settings pane for the track, filled from its pitchbendGrid; its OK sends the
	// fields with track.set (dialogEvent).
	void ControllerLanes::openGridDialog()
	{
		Rml::ElementDocument* dialog =
			m_dialog || m_gridTrack == 0 ? nullptr : loadDialog("pitchbend-grid-settings.rml");
		if (dialog == nullptr)
			return;
		const engine::PitchbendGrid grid = gridOf(m_pitchbendGrid);
		if (Rml::Element* show = dialog->GetElementById("grid-show"))
		{
			if (grid.show)
				show->SetAttribute("checked", "");
			else
				show->RemoveAttribute("checked");
		}
		if (Rml::Element* up = dialog->GetElementById("grid-up"))
			up->SetAttribute("value", std::to_string(grid.up));
		if (Rml::Element* down = dialog->GetElementById("grid-down"))
			down->SetAttribute("value", std::to_string(grid.down));
		if (Rml::Element* link = dialog->GetElementById("grid-link"))
		{
			if (grid.link)
				link->SetAttribute("checked", "");
			else
				link->RemoveAttribute("checked");
		}
		dialog->AddEventListener(Rml::EventId::Click, this);
		dialog->Show(Rml::ModalFlag::Modal);
		m_dialog = dialog->GetObserverPtr();
	}

	void ControllerLanes::dialogEvent(Rml::Event& event)
	{
		const Rml::Element* element = event.GetTargetElement();
		while (element != nullptr && !element->HasAttribute("result"))
			element = element->GetParentNode();
		Rml::Element* list = event.GetCurrentElement()->GetElementById("zoom-presets-list");
		if (element == nullptr || attribute(*element, "result") != "ok")
		{
			// A row's Delete button marks the row deleted, for the dialog's style sheet to hide it.
			if (const Rml::Element* button = event.GetTargetElement();
				list != nullptr && button->GetTagName() == "button")
				if (Rml::Element* row = button->GetParentNode(); row != nullptr && row->IsClassSet("preset"))
					row->SetClass("deleted", true);
			return;
		}
		// The Grid Settings pane's OK (p. 1175): the fields go to the track with track.set.
		if (const Rml::Element* show = event.GetCurrentElement()->GetElementById("grid-show"); show != nullptr)
		{
			Json grid = {{"show", show->HasAttribute("checked")}};
			if (const Rml::Element* up = event.GetCurrentElement()->GetElementById("grid-up"))
				grid["up"] = static_cast<int64_t>(std::lround(up->GetAttribute<double>("value", 2.0)));
			if (const Rml::Element* down = event.GetCurrentElement()->GetElementById("grid-down"))
				grid["down"] = static_cast<int64_t>(std::lround(down->GetAttribute<double>("value", -2.0)));
			if (const Rml::Element* link = event.GetCurrentElement()->GetElementById("grid-link"))
				grid["link"] = link->HasAttribute("checked");
			// With Link on, track.set lets a given up range win: a changed Down goes alone, so that Up follows it.
			if (grid.value("link", false) && grid.contains("down") &&
				grid.at("down") != m_pitchbendGrid.value("down", -2) &&
				grid.value("up", 2) == m_pitchbendGrid.value("up", 2))
				grid.erase("up");
			if (m_gridTrack != 0)
				m_binding.send("track.set", {{"track", m_gridTrack}, {"pitchbendGrid", std::move(grid)}});
			return;
		}
		if (list != nullptr)
		{
			// The presets that weren't deleted, renamed as typed, from those the dialog listed.
			Json presets = Json::array();
			std::vector<std::string> oldNames;
			Rml::ElementList rows;
			list->QuerySelectorAll(rows, ".preset");
			for (Rml::Element* row : rows)
			{
				const int index = row->GetAttribute<int>("index", -1);
				if (row->IsClassSet("deleted") || index < 0 || index >= static_cast<int>(m_organized.size()))
					continue;
				Json preset = m_organized[static_cast<size_t>(index)];
				oldNames.push_back(preset.value("name", std::string()));
				if (const std::string text = presetdialog::valueOf(row->QuerySelector("input")); !text.empty())
					preset["name"] = text;
				presets.push_back(std::move(preset));
			}
			// Names stay unique, as the setup menu finds presets by name: a row renamed to a name another kept
			// preset has keeps its old name, until no two share one.
			for (bool changed = true; changed;)
			{
				changed = false;
				for (size_t i = 0; i < presets.size(); ++i)
				{
					const std::string name = presets[i].value("name", std::string());
					const auto same = std::count_if(presets.begin(), presets.end(),
						[&](const Json& preset) { return preset.value("name", std::string()) == name; });
					if (same > 1 && name != oldNames[i])
					{
						presets[i]["name"] = oldNames[i];
						changed = true;
					}
				}
			}
			m_binding.send("settings.set", {{"key", "ui.controllerLanePresets"}, {"value", presets}});
			return;
		}
		auto* field =
			dynamic_cast<Rml::ElementFormControl*>(event.GetCurrentElement()->GetElementById("lane-preset-name"));
		const std::string name = field != nullptr ? field->GetValue() : std::string();
		if (name.empty())
			return;
		Json lanes = Json::array();
		for (const Lane& lane : m_lanes)
			lanes.push_back(laneSpec(lane));
		Json presets = Json::array();
		for (const Json& preset : m_presets)
			if (preset.value("name", std::string()) != name)
				presets.push_back(preset);
		presets.push_back({{"name", name}, {"lanes", lanes}});
		m_binding.send("settings.set", {{"key", "ui.controllerLanePresets"}, {"value", presets}});
	}

	void ControllerLanes::press(Rml::Event& event)
	{
		// The document's mousedown (ProcessEvent) has normally ended a gesture whose mouseup never came already; this
		// ends one that went on while the root moved to another document.
		cancel();
		begin(event);
		if (m_gesture != Gesture::None)
			listen(true);
	}

	void ControllerLanes::cancel()
	{
		listen(false);
		endFeedback();
		if (m_range)
		{
			m_range.reset();
			placeItems(); // hides the selection rectangle
		}
		if (m_gesture == Gesture::Divider)
			placeDivider(m_view.value("lanesHeight", 0)); // back to the height the view has
		m_gesture = Gesture::None;
		showBend(std::nullopt);
	}

	void ControllerLanes::listen(bool on)
	{
		if (Rml::Element* listened = m_listened.get())
		{
			listened->RemoveEventListener(Rml::EventId::Mouseup, this);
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
				// In the capture phase: before the press reaches the root or anything else in the window.
				top->AddEventListener(Rml::EventId::Mousedown, this, true);
				m_listened = top->GetObserverPtr();
			}
	}

	void ControllerLanes::begin(Rml::Event& event)
	{
		// A drag of the divider (p. 1158), a drag element, sizes the lane list, wherever the mouse goes.
		if (const Rml::Element* target = event.GetTargetElement();
			target != nullptr && target->IsClassSet("controller-lanes-divider"))
		{
			Rml::Element* list = m_root.get()->QuerySelector(".controller-lane-list");
			const Rml::Context* context = m_root.get()->GetContext();
			const float ratio = context != nullptr ? context->GetDensityIndependentPixelRatio() : 1.0F;
			if (list == nullptr)
				return;
			m_dividerFrom = {
				event.GetParameter("mouse_y", 0.0F), list->GetBox().GetSize(Rml::BoxArea::Border).y / ratio};
			m_gesture = Gesture::Divider;
			return;
		}
		// A press on a curve handle of a ramp starts bending it (p. 1182); on a step's, it changes nothing, and a
		// double click toggles the curve type (p. 1181).
		if (const Rml::Element* handle = withAttribute(event.GetTargetElement(), "curve-handle", m_root.get()))
		{
			const std::optional<size_t> shown = laneAt(event.GetTargetElement());
			if (!shown || attribute(*handle, "curve") != "ramp")
				return;
			for (const Item& item : items(m_lanes[*shown]))
				if (item.editable && item.ramp && item.part == idAttribute(*handle, "part") &&
					item.id == idAttribute(*handle, "controller"))
				{
					m_lane = *shown;
					m_pressedAt = at(event, m_lane);
					m_pressed = item;
					m_gesture = Gesture::Bend;
				}
			return;
		}
		const std::optional<size_t> lane = laneAt(event.GetTargetElement());
		if (!lane)
			return;
		m_lane = *lane;
		m_pressedAt = at(event, m_lane);
		m_ctrl = event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0;
		m_snapOff = m_ctrl == (!m_snaps || m_snaps());
		const bool shift = event.GetParameter("shift_key", 0) != 0;
		const Lane& shown = m_lanes[m_lane];
		if (shown.type == "articulations")
		{
			pressArticulation(event);
			return;
		}
		const bool notes = isNoteLane(shown.type);
		m_pressed.reset();
		if (const Rml::Element* element =
				withAttribute(event.GetTargetElement(), notes ? "note" : "controller", m_root.get()))
			for (const Item& item : items(shown))
				if (item.editable && item.part == idAttribute(*element, "part") &&
					item.id == idAttribute(*element, notes ? "note" : "controller"))
					m_pressed = item;
		if (notes && !m_pressed)
			m_pressed = noteNear(shown, m_pressedAt.first);
		m_painted.clear();
		// A press on the controller event editor's frame keeps it open; a press anywhere else on the lanes closes it.
		const Rml::Element* editor = withAttribute(event.GetTargetElement(), "smart-editor", m_root.get());
		if (m_editor && editor == nullptr)
			closeEditor();
		if (m_tool == "mute" && !notes)
		{
			// A click on an event toggles its mute; a drag from beside the events draws the rectangle whose release
			// toggles those it encloses, as in the list editor (#2454, p. 1255).
			if (m_pressed)
			{
				muteControllers({*m_pressed});
				return;
			}
			const int64_t atTicks = std::llround(m_pressedAt.first);
			m_range = {{m_lane, {atTicks, atTicks, m_pressedAt.second, m_pressedAt.second}}};
			m_gesture = Gesture::Range;
			placeItems(); // shows the rectangle
			return;
		}
		if (m_tool == "objectSelection")
		{
			// A press on one of the editor's smart controls drags it (p. 1187); Alt (Opt) chooses the control's
			// other mode, as the manual has it.
			if (const Rml::Element* handle = withAttribute(event.GetTargetElement(), "smart", m_root.get()))
			{
				if (m_editor && m_editor->first == m_lane && editor != nullptr)
				{
					m_smart = smartMode(attribute(*handle, "smart"), event.GetParameter("alt_key", 0) != 0);
					m_smartAt = m_pressedAt;
					m_gesture = Gesture::Smart;
				}
				return;
			}
			if (editor != nullptr)
				return;
			if (!m_pressed)
			{
				if (!notes && !shift)
				{
					// A drag from beside the events draws the selection rectangle, which opens the controller event
					// editor on release (p. 1187); a click beside the events deselects them, in finishRange. Shift
					// and a click beside them keeps the selection.
					const int64_t atTicks = std::llround(m_pressedAt.first);
					m_range = {{m_lane, {atTicks, atTicks, m_pressedAt.second, m_pressedAt.second}}};
					m_gesture = Gesture::Range;
					placeItems(); // shows the rectangle
				}
				return;
			}
			Item& pressed = *m_pressed;
			if (!notes && (shift || m_ctrl || !pressed.selected))
			{
				// A click selects the event, Shift or Ctrl (Cmd) and a click adds or removes it.
				Json selection = Json::array();
				if (shift || m_ctrl)
					for (const Json& each : m_view.value("controllerSelection", Json::array()))
						if (each.at("part") != pressed.part || each.at("controller") != pressed.id)
							selection.push_back(each);
				if (!(shift || m_ctrl) || !pressed.selected)
					selection.push_back({{"part", pressed.part}, {"controller", pressed.id}});
				setView({{"controllerSelection", selection}});
				if (shift || m_ctrl)
					return;
				pressed.selected = true;
			}
			if (isSymbolLane(shown.type))
				return; // no value to drag
			m_gesture = Gesture::Value;
			feedback(m_pressed, pressed.value);
		}
		else if (isSymbolLane(shown.type) && m_tool != "erase")
		{
			if (m_tool == "draw")
				addSymbol(shown);
		}
		else if (m_tool == "draw" || (m_tool == "line" && m_lineMode == "paint"))
		{
			m_gesture = Gesture::Paint;
			m_editExisting =
				m_tool == "draw" && shown.type == "polyPressure" && m_ctrl && event.GetParameter("alt_key", 0) != 0;
			m_painted.emplace_back(std::llround(m_pressedAt.first), m_pressedAt.second);
			feedback(m_pressed, m_pressedAt.second);
		}
		else if (m_tool == "line")
		{
			m_gesture = Gesture::Line;
			m_lineOffset = 0.0;
			m_lineExponent = 0.0;
			m_linePhase = 0.0;
			m_linePulse = 0.0;
			m_linePeriod = 0;
			m_lineLast = m_pressedAt;
			m_lineEnd = m_pressedAt;
		}
		else if (m_tool == "erase" && m_pressed && !notes)
		{
			edit(m_strings.text("undo.erase"),
				Json::array({{{"command", "controller.remove"},
					{"parameters", {{"part", m_pressed->part}, {"controllers", Json::array({m_pressed->id})}}}}}));
		}
	}

	int ControllerLanes::dividerHeight(const Rml::Event& event) const
	{
		const Rml::Context* context = m_root.get() != nullptr ? m_root.get()->GetContext() : nullptr;
		const float ratio = context != nullptr ? context->GetDensityIndependentPixelRatio() : 1.0F;
		// Up makes the lanes higher; at least a dp, since 0 is the stylesheet's height, and at most what editor.set
		// takes.
		const float moved = (m_dividerFrom.first - event.GetParameter("mouse_y", 0.0F)) / ratio;
		return std::clamp(static_cast<int>(std::lround(m_dividerFrom.second + moved)), 1, maxHeight());
	}

	int ControllerLanes::maxHeight() const
	{
		return std::clamp(room(), 1, g_maxLanesHeight);
	}

	int ControllerLanes::room() const
	{
		Rml::Element* root = m_root.get();
		Rml::Element* editor = root != nullptr ? root->GetParentNode() : nullptr;
		Rml::Element* list = root != nullptr ? root->QuerySelector(".controller-lane-list") : nullptr;
		const Rml::Context* context = root != nullptr ? root->GetContext() : nullptr;
		if (editor == nullptr || list == nullptr)
			return g_maxLanesHeight;
		Rml::Element* body = editor->QuerySelector(".key-editor-body");
		if (body == nullptr)
			return g_maxLanesHeight;
		// What the editor has, less the rows above the note display, the lanes' own rows besides the list (the
		// footer), and the note display's minimum.
		float rest = editor->GetBox().GetSize(Rml::BoxArea::Content).y -
			(body->GetAbsoluteOffset(Rml::BoxArea::Margin).y - editor->GetAbsoluteOffset(Rml::BoxArea::Content).y);
		rest -= root->GetBox().GetSize(Rml::BoxArea::Margin).y - list->GetBox().GetSize(Rml::BoxArea::Border).y;
		const float ratio = context != nullptr ? context->GetDensityIndependentPixelRatio() : 1.0F;
		return static_cast<int>(std::floor(rest / ratio)) - g_minNoteDisplay;
	}

	bool ControllerLanes::fit()
	{
		// The divider's minimum for the note display holds for the drag, and after it while the editor has room for
		// that and the footer; in a lower editor the list keeps 1 dp, as a drag there does (maxHeight), and the note
		// display gives way gradually. Not in the in-place editor, whose lanes keep their track's lane.
		const Rml::Element* root = m_root.get();
		const int asked = m_view.value("lanesHeight", 0);
		if (root == nullptr || asked <= 0 || m_gesture == Gesture::Divider || root->IsClassSet("lanes-hidden") ||
			root->Closest(".in-place-editor") != nullptr)
			return false;
		const int available = room();
		const int height = std::min(asked, std::max(available, 1));
		if (height == m_placed)
			return false;
		placeDivider(height);
		return true;
	}

	void ControllerLanes::drag(Rml::Event& event)
	{
		if (m_gesture == Gesture::Divider)
		{
			placeDivider(dividerHeight(event));
		}
		else if (m_gesture == Gesture::Bend)
		{
			showBend(bentBy(at(event, m_lane).second));
		}
		else if (m_gesture == Gesture::Value && m_pressed)
		{
			feedback(m_pressed, m_pressed->value + at(event, m_lane).second - m_pressedAt.second);
		}
		else if (m_gesture == Gesture::Paint)
		{
			const auto [ticks, value] = at(event, m_lane);
			m_painted.emplace_back(std::llround(ticks), value);
			if (m_lane < m_lanes.size())
				feedback(noteNear(m_lanes[m_lane], ticks), value);
		}
		else if (m_gesture == Gesture::Range && m_range && m_range->first == m_lane)
		{
			// The rectangle grows from where the press was to where the mouse is.
			const auto [ticks, value] = at(event, m_lane);
			Rectangle& rect = m_range->second;
			rect.from = std::llround(std::min(m_pressedAt.first, ticks));
			rect.to = std::llround(std::max(m_pressedAt.first, ticks));
			rect.valueFrom = std::min(m_pressedAt.second, value);
			rect.valueTo = std::max(m_pressedAt.second, value);
			placeItems();
		}
		else if (m_gesture == Gesture::Line)
		{
			// The line tool's modifier keys (p. 1186) shape the curve while the drag goes on: Alt (Opt) moves the
			// whole curve, Shift the parabola's exponent, Ctrl (Cmd) the periodic modes' phase, Shift+Ctrl their
			// pulse, and Shift alone sets their period freely, a multiple of the quantize grid with Snap on.
			const auto [ticks, value] = at(event, m_lane);
			const bool ctrl = event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0;
			const bool alt = event.GetParameter("alt_key", 0) != 0;
			const bool shift = event.GetParameter("shift_key", 0) != 0;
			const double dx = ticks - m_lineLast.first;
			const double dy = value - m_lineLast.second;
			const auto gridTicks = static_cast<double>(grid());
			if (m_lineMode == "parabola")
			{
				if (alt)
				{
					m_lineOffset += dy;
				}
				else if (shift && !ctrl)
				{
					m_lineExponent += 4.0 * dy;
				}
			}
			else if (m_lineMode != "line" && m_lineMode != "paint")
			{
				if (alt && ctrl)
				{
					m_lineOffset += dy;
				}
				else if (ctrl && shift)
				{
					m_linePulse = std::clamp(0.5 + (dx / gridTicks), 0.01, 0.99);
				}
				else if (ctrl)
				{
					m_linePhase += dx / gridTicks;
				}
				else if (shift)
				{
					const double length = ticks - m_pressedAt.first;
					m_linePeriod = m_snapOff
						? std::llround(std::max(length, 1.0))
						: std::max<int64_t>(grid(), std::llround(std::round(length / gridTicks) * gridTicks));
				}
			}
			// A move that shapes the curve doesn't move the line's end: the line ends where the last plain move
			// went, so that Alt (Opt) moves the whole curve instead of changing its shape (p. 1186).
			if (!lineShapes(ctrl, alt, shift))
				m_lineEnd = {ticks, value};
			m_lineLast = {ticks, value};
		}
	}

	bool ControllerLanes::lineShapes(bool ctrl, bool alt, bool shift) const
	{
		if (m_lineMode == "parabola")
			return alt || (shift && !ctrl);
		if (m_lineMode != "line" && m_lineMode != "paint")
			return ctrl; // the phase (Ctrl) and the pulse (Shift+Ctrl); Shift alone sets the period, not the end
		return false;
	}

	std::optional<ControllerLanes::Item> ControllerLanes::noteNear(const Lane& lane, double ticks) const
	{
		std::optional<Item> nearest;
		const int64_t from = cell(ticks, grid());
		const int64_t to = nextGridLine(m_time.signatures, from, grid());
		for (const Item& item : items(lane))
			if (item.editable && item.start >= from && item.start < to &&
				(!nearest ||
					std::abs(static_cast<double>(item.start) - ticks) <
						std::abs(static_cast<double>(nearest->start) - ticks)))
				nearest = item;
		return nearest;
	}

	void ControllerLanes::feedback(const std::optional<Item>& note, double value)
	{
		if (!m_feedback || !note || m_lane >= m_lanes.size() || m_lanes[m_lane].type != "velocity" ||
			!m_view.value("acousticFeedback", false))
			return;
		for (const Part& part : m_parts)
		{
			if (part.id != note->part)
				continue;
			for (const Json& each : part.json.at("notes"))
				if (each.at("id") == note->id)
				{
					const std::pair<int, int> now = {each.at("pitch").get<int>(),
						std::clamp(static_cast<int>(std::lround(std::clamp(value, 0.0, 1.0) * 127.0)), 1, 127)};
					if (m_sounding != now)
						m_feedback(now.first, now.second);
					m_sounding = now;
				}
		}
	}

	void ControllerLanes::endFeedback()
	{
		if (std::exchange(m_sounding, std::nullopt) && m_feedback)
			m_feedback(std::nullopt, 0);
	}

	void ControllerLanes::release(Rml::Event& event)
	{
		listen(false);
		endFeedback();
		const Gesture gesture = std::exchange(m_gesture, Gesture::None);
		if (gesture == Gesture::Divider)
		{
			// Keep the dragged height until the view brings it back: the draw of this step runs fit, which would
			// else find the old height and flash the lanes back to it.
			const int height = dividerHeight(event);
			m_view["lanesHeight"] = height;
			setView({{"lanesHeight", height}});
			return;
		}
		if (gesture == Gesture::None || m_lane >= m_lanes.size())
		{
			m_bendPreview.reset(); // its lane is gone
			return;
		}
		const std::pair<double, double> end = at(event, m_lane);
		if (gesture == Gesture::Value)
		{
			finishValue(m_lane, end.second);
		}
		else if (gesture == Gesture::Paint)
		{
			m_painted.emplace_back(std::llround(end.first), end.second);
			finishPaint(m_lane);
		}
		else if (gesture == Gesture::Range)
		{
			finishRange(m_lane, end, m_snapOff);
		}
		else if (gesture == Gesture::Smart)
		{
			finishSmart(m_lane, end);
		}
		else if (gesture == Gesture::Bend)
		{
			finishBend(m_lane, end.second);
		}
		else
		{
			// The release is a move too: with no shaping modifier held it sets the line's end. Ctrl (Cmd) held at
			// the release reverses the parabola (p. 1186).
			const bool ctrl = event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0;
			const bool alt = event.GetParameter("alt_key", 0) != 0;
			const bool shift = event.GetParameter("shift_key", 0) != 0;
			if (!lineShapes(ctrl, alt, shift))
				m_lineEnd = end;
			finishLine(m_lane, m_lineEnd, m_snapOff, m_lineMode == "parabola" && ctrl);
		}
	}

	// The curve's middle moves by as much as the mouse went since the press, so a press off the handle's center that
	// is released in place changes nothing. Its distance from the straight line, as a share of the ramp's travel, up
	// positive, gives the bend. A ramp whose two values are equal has no travel to bend.
	std::optional<double> ControllerLanes::bentBy(double value) const
	{
		if (!m_pressed || m_pressed->value == m_pressed->rampValue || value == m_pressedAt.second)
			return std::nullopt;
		const double travel = std::abs(m_pressed->value - m_pressed->rampValue);
		const double middle = rampAt(*m_pressed, 0.5) + (value - m_pressedAt.second);
		double bend = engine::midi::rampBend((middle - ((m_pressed->value + m_pressed->rampValue) / 2.0)) / travel);
		// Near the straight line the ramp is straight, as the mouse can't be put on a pixel's fraction of it.
		if (std::abs(bend) < 0.04)
			bend = 0.0;
		if (std::abs(bend - m_pressed->bend) < 0.01)
			return std::nullopt;
		return bend;
	}

	// Draws the pressed ramp with the bend, without one as the project has it. It adds what pieces its line lacks and
	// takes no element away, unlike a render: the element under the mouse gone, its mouseup would be lost.
	void ControllerLanes::showBend(std::optional<double> bend)
	{
		if (bend == m_bendPreview)
			return;
		m_bendPreview = bend;
		Rml::Element* area = m_root.get() != nullptr
			? m_root.get()->QuerySelector(".controller-lane-area[lane=\"" + std::to_string(m_lane) + "\"]")
			: nullptr;
		if (area == nullptr || m_lane >= m_items.size() || !m_pressed)
			return;
		// The area's children after its overlays: a step per item, then the lines of the ramps.
		int child = overlays(*area) + static_cast<int>(m_items[m_lane].size());
		for (Item& item : m_items[m_lane])
		{
			if (item.part != m_pressed->part || item.id != m_pressed->id)
			{
				child += rampSegments(item);
				continue;
			}
			const Rml::Element* line = area->GetChild(child);
			if (line != nullptr && rampSegments(item) == 1)
			{
				for (int piece = 1; piece < 16; ++piece)
					area->InsertBefore(line->Clone(), line->GetNextSibling());
				m_rml.clear(); // the next render builds the lanes anew
			}
			item.bend = bend.value_or(m_pressed->bend);
			item.dragged = true;
			placeItems();
			return;
		}
	}

	void ControllerLanes::finishBend(size_t lane, double value)
	{
		const std::optional<double> bend = lane < m_lanes.size() ? bentBy(value) : std::nullopt;
		if (!bend || !m_pressed)
		{
			showBend(std::nullopt);
			return;
		}
		// The preview's elements stay until the project brings the bend back.
		m_bendPreview.reset();
		edit(m_strings.text("undo.changeControllers"),
			Json::array({{{"command", "controller.set"},
				{"parameters",
					{{"part", m_pressed->part},
						{"controllers", Json::array({{{"id", m_pressed->id}, {"bend", *bend}}})}}}}}));
	}

	// A drag of a value moves the pressed item's value, and with a selected one the values of all selected ones
	// of the lane, by as much as the mouse went.
	void ControllerLanes::finishValue(size_t lane, double value)
	{
		if (!m_pressed || value == m_pressedAt.second)
			return;
		const Lane& shown = m_lanes[lane];
		const double delta = value - m_pressedAt.second;
		std::map<uint64_t, Json> changes;
		for (const Item& item : items(shown))
			if (item.editable &&
				((item.part == m_pressed->part && item.id == m_pressed->id) || (m_pressed->selected && item.selected)))
				changes[item.part].push_back(isNoteLane(shown.type)
						? noteChange(shown, item.id, item.value + delta)
						: controllerChange(shown, item.id, item.value + delta));
		Json commands = Json::array();
		for (auto& [part, items] : changes)
			commands.push_back({{"command", isNoteLane(shown.type) ? "note.set" : "controller.set"},
				{"parameters", {{"part", part}, {isNoteLane(shown.type) ? "notes" : "controllers", items}}}});
		edit(m_strings.text(isNoteLane(shown.type) ? "undo.changeNotes" : "undo.changeControllers"),
			std::move(commands));
	}

	// Painting (p. 1180): on a note lane the notes from the first point to the last take the value painted nearest
	// to them, and a click on a bar its value; on a controller lane an event at every step of the length quantize
	// painted over, replacing the lane's events there. On a poly pressure lane Ctrl+Alt (Cmd+Opt) edits its events
	// (p. 1180): those from the first point to the last take the value painted there, as notes do, and none is added.
	void ControllerLanes::finishPaint(size_t lane)
	{
		const Lane& shown = m_lanes[lane];
		std::stable_sort(
			m_painted.begin(), m_painted.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
		// The value painted at a position: between two points on the line from one to the other.
		const auto valueAt = [this](int64_t ticks)
		{
			const auto next = std::lower_bound(m_painted.begin(), m_painted.end(), ticks,
				[](const auto& point, int64_t at) { return point.first < at; });
			if (next == m_painted.begin())
				return next->second;
			if (next == m_painted.end())
				return m_painted.back().second;
			const auto before = std::prev(next);
			if (next->first == before->first)
				return next->second;
			const double t =
				static_cast<double>(ticks - before->first) / static_cast<double>(next->first - before->first);
			return before->second + ((next->second - before->second) * t);
		};
		Json commands = Json::array();
		if (isNoteLane(shown.type))
		{
			// The cells of the quantize grid painted over, at least the one clicked.
			const int64_t from = cell(static_cast<double>(m_painted.front().first), grid());
			const int64_t to = std::max(m_painted.back().first, nextGridLine(m_time.signatures, from, grid()) - 1);
			std::map<uint64_t, Json> changes;
			for (const Item& item : items(shown))
				if (item.editable &&
					((m_pressed && item.part == m_pressed->part && item.id == m_pressed->id) ||
						(item.start >= from && item.start <= to)))
					changes[item.part].push_back(noteChange(shown, item.id, valueAt(item.start)));
			for (auto& [part, items] : changes)
				commands.push_back({{"command", "note.set"}, {"parameters", {{"part", part}, {"notes", items}}}});
			edit(m_strings.text("undo.changeNotes"), std::move(commands));
			return;
		}
		if (m_editExisting)
		{
			std::map<uint64_t, Json> changes;
			for (const Item& item : items(shown))
				if (item.editable && item.start >= m_painted.front().first && item.start <= m_painted.back().first)
					changes[item.part].push_back(controllerChange(shown, item.id, valueAt(item.start)));
			for (auto& [part, items] : changes)
				commands.push_back(
					{{"command", "controller.set"}, {"parameters", {{"part", part}, {"controllers", items}}}});
			edit(m_strings.text("undo.changeControllers"), std::move(commands));
			return;
		}
		// The part where the paint started, wherever it ended.
		const Part* part = partAt(std::llround(m_pressedAt.first));
		if (part == nullptr)
			return;
		// An event at every step from the first point to the last, or only where the mouse went with snap off.
		std::map<int64_t, double> events; // project ticks
		if (m_snapOff)
		{
			for (const auto& [ticks, value] : m_painted)
				events[ticks] = value;
		}
		else
		{
			const int64_t step = lengthQuantize();
			for (int64_t at = cell(static_cast<double>(m_painted.front().first), step); at <= m_painted.back().first;
				at = nextGridLine(m_time.signatures, at, step))
				events[at] = valueAt(std::max(at, m_painted.front().first));
		}
		for (auto event = events.begin(); event != events.end();)
			event = event->first >= part->start && event->first < part->end ? std::next(event) : events.erase(event);
		if (events.empty())
			return;
		const int channel = laneChannel(shown, *part, events.begin()->first, events.rbegin()->first);
		Json removed = Json::array();
		for (const Item& item : items(shown))
			if (item.part == part->id && item.start >= events.begin()->first && item.start <= events.rbegin()->first)
				removed.push_back(item.id);
		if (!removed.empty())
			commands.push_back(
				{{"command", "controller.remove"}, {"parameters", {{"part", part->id}, {"controllers", removed}}}});
		Json added = Json::array();
		for (const auto& [ticks, value] : events)
		{
			Json event = {{"position", ticks - part->start}, {"type", shown.type}, {"channel", channel}};
			if (shown.type == "program")
				event["number"] = std::lround(std::clamp(value, 0.0, 1.0) * 127.0);
			else
				event["value"] = std::clamp(value, 0.0, 1.0);
			if (lanePerNumber(shown.type))
				event["number"] = shown.number;
			added.push_back(event);
		}
		commands.push_back(
			{{"command", "controller.add"}, {"parameters", {{"part", part->id}, {"controllers", added}}}});
		edit(m_strings.text("undo.addControllers"), std::move(commands));
	}

	// The line tool (p. 1186): controller.line in its mode from where the drag started to where it ended, in the
	// part where it started, with the modifier keys the drag held shaping the curve; the quantize grid is a period,
	// the length quantize the density of the events. On a note lane it changes the selected notes of the part, or
	// all of them without a selection there. On a controller lane it replaces the events of every channel in the
	// range, as painting does, and draws on the channel of the lane's events there (laneChannel).
	void ControllerLanes::finishLine(size_t lane, const std::pair<double, double>& end, bool snapOff, bool reverse)
	{
		const Lane& shown = m_lanes[lane];
		std::pair<int64_t, double> first{snap(m_pressedAt.first, snapOff), m_pressedAt.second};
		std::pair<int64_t, double> last{snap(end.first, snapOff), end.second};
		const Part* part = partAt(first.first);
		if (part == nullptr)
			return;
		if (last.first < first.first)
			std::swap(first, last);
		first.first = std::max(first.first, part->start);
		last.first = std::clamp(last.first, first.first, part->end - 1);
		Json spec = laneSpec(shown);
		Json commands = Json::array();
		if (!isNoteLane(shown.type))
		{
			const int channel = laneChannel(shown, *part, first.first, last.first);
			spec["channel"] = channel;
			Json others = Json::array();
			for (const Item& item : items(shown))
				if (item.part == part->id && item.channel != channel && item.start >= first.first &&
					item.start <= last.first)
					others.push_back(item.id);
			if (!others.empty())
				commands.push_back(
					{{"command", "controller.remove"}, {"parameters", {{"part", part->id}, {"controllers", others}}}});
		}
		Json parameters = {{"part", part->id}, {"lane", spec}, {"mode", m_lineMode},
			{"from", {{"position", first.first - part->start}, {"value", fieldValue(shown.type, first.second)}}},
			{"to", {{"position", last.first - part->start}, {"value", fieldValue(shown.type, last.second)}}},
			{"density", lengthQuantize()}, {"period", m_linePeriod > 0 ? m_linePeriod : grid()}};
		// The modifier keys the drag held (p. 1186): Ctrl reverses the parabola, Alt moves the whole curve, Shift
		// the parabola's exponent or the periodic modes' period, Ctrl their phase and Shift+Ctrl their pulse.
		if (reverse)
			parameters["reverse"] = true;
		if (m_lineOffset != 0.0)
			parameters["offset"] = m_lineOffset;
		if (m_lineMode == "parabola" && m_lineExponent != 0.0)
			parameters["exponent"] = std::clamp(2.0 + m_lineExponent, 0.25, 16.0);
		if (m_lineMode != "line" && m_lineMode != "parabola" && m_lineMode != "paint")
		{
			if (m_linePhase != 0.0)
				parameters["phase"] = m_linePhase;
			if (m_linePulse != 0.0)
				parameters["pulse"] = m_linePulse;
		}
		if (isNoteLane(shown.type))
		{
			Json notes = Json::array();
			for (const Item& item : items(shown))
				if (item.part == part->id && item.selected)
					notes.push_back(item.id);
			if (!notes.empty())
				parameters["notes"] = notes;
		}
		commands.push_back({{"command", "controller.line"}, {"parameters", std::move(parameters)}});
		edit(m_strings.text("undo.drawControllerLine"), std::move(commands));
	}

	// A drag from beside the events drew the selection rectangle (p. 1187): the lane's editable events inside it
	// become the controller selection, and with any of them the controller event editor opens over the rectangle. A
	// click beside the events deselects them.
	void ControllerLanes::finishRange(size_t lane, const std::pair<double, double>& end, bool snapOff)
	{
		std::optional<Rectangle> rect;
		if (m_range && m_range->first == lane)
			rect = m_range->second;
		m_range.reset();
		placeItems(); // hides the rectangle
		if (!rect || lane >= m_lanes.size())
			return;
		rect->from = std::llround(std::min(static_cast<double>(rect->from), end.first));
		rect->to = std::llround(std::max(static_cast<double>(rect->to), end.first));
		rect->valueFrom = std::min(rect->valueFrom, end.second);
		rect->valueTo = std::max(rect->valueTo, end.second);
		if (rect->from == rect->to && rect->valueFrom == rect->valueTo)
		{
			// A click beside the events, which deselects them; with the mute tool it changes and selects nothing.
			if (!m_ctrl && m_tool == "objectSelection")
				setView({{"controllerSelection", Json::array()}});
			return;
		}
		// On a lane of events without a value the rectangle takes what starts between its sides, whatever its height.
		if (isSymbolLane(m_lanes[lane].type))
		{
			rect->valueFrom = 0.0;
			rect->valueTo = 1.0;
		}
		// The edges snap to the quantize grid, as the line tool's do.
		rect->from = snap(static_cast<double>(rect->from), snapOff);
		rect->to = snap(static_cast<double>(rect->to), snapOff);
		if (m_tool == "mute")
		{
			// The mute tool's rectangle toggles the mute of the events it encloses, as the list editor's (#2454,
			// p. 1255), without selecting them or opening the editor.
			std::vector<Item> targets;
			for (const Item& item : items(m_lanes[lane]))
				if (item.editable && item.start >= rect->from && item.start <= rect->to &&
					item.value >= rect->valueFrom && item.value <= rect->valueTo)
					targets.push_back(item);
			muteControllers(targets);
			return;
		}
		Json selection = Json::array();
		for (const Item& item : items(m_lanes[lane]))
			if (item.editable && item.start >= rect->from && item.start <= rect->to && item.value >= rect->valueFrom &&
				item.value <= rect->valueTo)
				selection.push_back({{"part", item.part}, {"controller", item.id}});
		setView({{"controllerSelection", selection}});
		if (!selection.empty() && !isSymbolLane(m_lanes[lane].type)) // p. 1187
			openEditor(lane, *rect);
	}

	void ControllerLanes::openEditor(size_t lane, const Rectangle& rectangle)
	{
		m_editor = {{lane, rectangle}};
		placeItems();
	}

	void ControllerLanes::closeEditor()
	{
		if (!m_editor)
			return;
		m_editor.reset();
		placeItems();
	}

	bool ControllerLanes::editorValid() const
	{
		// Only the lane matters here, not the selection: the view's selection may be on its way while the editor
		// opens, and a stale change must not close it.
		return m_editor && m_editor->first < m_lanes.size() && !isNoteLane(m_lanes[m_editor->first].type) &&
			m_lanes[m_editor->first].type != "articulations" && !isSymbolLane(m_lanes[m_editor->first].type);
	}

	// A drag of one of the controller event editor's smart controls (p. 1187) sends controller.transform for the
	// selected events of the editor's range, one command per part in one undo step. Every part gets the editor's
	// whole range, in its own ticks, so that the curve goes on over the parts' border, and one center for
	// scaleRelative; from and to may then lie outside a part. The drag's delta is in value units for the controls
	// that change values, and as a share of the range's width for those that move events, which also move the
	// editor's range with them.
	void ControllerLanes::finishSmart(size_t lane, const std::pair<double, double>& end)
	{
		if (!m_editor || m_editor->first != lane || lane >= m_lanes.size())
			return;
		Rectangle& rect = m_editor->second;
		const Lane& shown = m_lanes[lane];
		const bool moves = m_smart == "compressLeft" || m_smart == "compressRight" || m_smart == "stretch";
		const auto width = static_cast<double>(rect.to - rect.from);
		const double delta =
			moves ? (end.first - m_smartAt.first) / std::max(width, 1.0) : end.second - m_smartAt.second;
		std::map<uint64_t, Json> perPart;
		double lowest = 1.0;
		double highest = 0.0;
		for (const Item& item : items(shown))
		{
			if (!item.editable || item.start < rect.from || item.start > rect.to ||
				m_controllerSelection.count({item.part, item.id}) == 0)
				continue;
			if (m_partIndex.find(item.part) == m_partIndex.end())
				continue;
			perPart[item.part].push_back(item.id);
			lowest = std::min(lowest, item.value);
			highest = std::max(highest, item.value);
		}
		if (perPart.empty())
			return;
		const double center = (lowest + highest) / 2.0; // one center over all the parts' selected events
		Json commands = Json::array();
		for (auto& [part, ids] : perPart)
		{
			const Part& shownPart = m_parts[m_partIndex.at(part)];
			// The editor's whole range in the part's own ticks, not clipped to the part.
			const int64_t from = rect.from - shownPart.start;
			const int64_t to = rect.to - shownPart.start;
			commands.push_back({{"command", "controller.transform"},
				{"parameters",
					{{"part", part}, {"controllers", ids}, {"mode", m_smart}, {"from", from}, {"to", to},
						{"delta", delta}, {"center", center}}}});
		}
		edit(m_strings.text("undo.editControllerEvents"), std::move(commands));
		if (moves)
		{
			// The range moves with the drag as its edges would: Compress Left its start, Compress Right its end,
			// Stretch both around the middle.
			const auto from = static_cast<double>(rect.from);
			const auto to = static_cast<double>(rect.to);
			if (m_smart == "compressLeft")
			{
				rect.from = std::llround(from + (delta * width));
			}
			else if (m_smart == "compressRight")
			{
				rect.to = std::llround(to + (delta * width));
			}
			else
			{
				const double middle = (from + to) / 2.0;
				rect.from = std::llround(middle + ((from - middle) * (1.0 + delta)));
				rect.to = std::llround(middle + ((to - middle) * (1.0 + delta)));
			}
			placeItems(); // moves the editor's frame with the range
		}
	}

	std::string ControllerLanes::smartMode(const std::string& handle, bool alt)
	{
		if (handle == "tiltLeft")
			return alt ? "compressLeft" : "tiltLeft";
		if (handle == "tiltRight")
			return alt ? "compressRight" : "tiltRight";
		if (handle == "scaleAbsolute")
			return alt ? "scaleRelative" : "scaleAbsolute";
		return handle;
	}

	const Json* ControllerLanes::laneMap() const
	{
		const Json* found = nullptr;
		for (const Part& part : m_parts)
			if (const auto map = m_maps.find(part.map);
				map != m_maps.end() && (found == nullptr || Json(part.id) == m_view.value("activePart", Json())))
				found = &map->second;
		return found;
	}

	std::set<int> ControllerLanes::collapsedGroups() const
	{
		return m_view.value("collapsedGroups", Json::array()).get<std::set<int>>();
	}

	void ControllerLanes::setCollapsedGroups(const std::set<int>& groups)
	{
		setView({{"collapsedGroups", groups}});
	}

	std::string ControllerLanes::articulationArea(std::vector<Item>& items) const
	{
		const auto element = [this](const char* classes, const Item& item, const char* key, size_t row, bool muted)
		{
			// The object selection tool's arrow in a direction's upper left corner opens its event pop-up menu (p.
			// 1290).
			const bool arrow = std::string(key) == "controller" && item.editable && m_tool == "objectSelection";
			return std::string(R"(<div class=")") + classes + (item.selected ? " selected" : "") +
				(item.editable ? "" : " inactive") + (muted ? " muted" : "") + R"(" part=")" +
				std::to_string(item.part) + R"(" )" + key + R"(=")" + std::to_string(item.id) +
				R"(" articulation-row=")" + std::to_string(row) + R"(")" +
				(std::string(key) == "controller" && item.editable
						? R"( contextmenu="controller-articulation-menu)" + m_menuSuffix + R"(")"
						: std::string()) +
				">" +
				(arrow ? R"(<svg class="icon articulation-menu-arrow" src="../icons/general-arrow-down.svg" )"
						 R"(menu="controller-articulation-menu)" +
							m_menuSuffix + R"("/>)"
					   : std::string());
		};
		// The sound slots lane (p. 1287): the slot each note plays, as the map chooses it, in its color. Only the parts
		// whose track has the lane's map show (#1498). Hidden (Show/Hide Sound Slots Lane, #1580), its row beside the
		// lane's name stays without them.
		std::string rml = R"(<div class="articulation-row sound-slots">)";
		const Json* map = laneMap();
		for (const Part& part : m_parts)
		{
			if (map == nullptr || part.map != map->at("id") || !m_view.value("soundSlotsLane", true))
				continue;
			const Json& slots = map->at("slots");
			const std::map<uint64_t, size_t> chosen = engine::midi::soundSlots(*map, part.json);
			for (const Json& note : part.json.at("notes"))
			{
				const uint64_t id = note.at("id").get<uint64_t>();
				const auto slot = chosen.find(id);
				if (slot == chosen.end() || slot->second >= slots.size())
					continue;
				const Json& shown = slots.at(slot->second);
				const int64_t start = part.start + note.at("position").get<int64_t>();
				const std::string color = shown.value("color", std::string());
				items.push_back({part.id, id, start, start + note.at("length").get<int64_t>(), 0.0, 0, part.editable,
					false, color});
				const std::string name = Rml::StringUtilities::EncodeRml(shown.value("name", std::string()));
				const char* classes = "sound-slot";
				if (!color.empty())
					classes = lightColor(color) ? "sound-slot light" : "sound-slot dark";
				rml.append(R"(<div class=")")
					.append(classes)
					.append(part.editable ? "" : " inactive")
					.append(R"(" part=")")
					.append(std::to_string(part.id))
					.append(R"(" note=")")
					.append(std::to_string(id))
					.append(R"(" title=")")
					.append(name)
					.append(R"(">)")
					.append(name)
					.append("</div>");
			}
		}
		rml += "</div>";
		if (map == nullptr)
			return rml;
		const Json& articulations = map->at("articulations");
		// The directions and attributes of an articulation: directions last until the next direction of their group, a
		// reset has a width of its own (p. 1290); attributes are on their notes. In a collapsed group's row they have
		// their names.
		const auto articulationItems = [&](size_t row, bool named)
		{
			const Json& articulation = articulations.at(row);
			const std::string name = articulation.at("name").get<std::string>();
			const bool direction = articulation.at("type") == "direction";
			// The item in a collapsed group's row shows what the articulation shows in place of its name (#3381,
			// p. 1276), which stays the tooltip where a symbol or a text stands for it, its only name there.
			const std::string end =
				(named ? R"(<span title=")" + Rml::StringUtilities::EncodeRml(name) + R"(" data-i18n-user="">)" +
							ui::shownArticulation(articulation) + "</span>"
					   : std::string()) +
				"</div>";
			for (const Part& part : m_parts)
			{
				if (part.map != map->at("id"))
					continue;
				if (!direction)
				{
					for (const Json& note : part.json.at("notes"))
					{
						const auto names = note.value("articulations", std::vector<std::string>());
						if (std::find(names.begin(), names.end(), name) == names.end())
							continue;
						const uint64_t id = note.at("id").get<uint64_t>();
						const int64_t start = part.start + note.at("position").get<int64_t>();
						items.push_back({part.id, id, start, start + note.at("length").get<int64_t>(), 0.0, 0,
							part.editable, attributeSelected(part.id, id, name), std::string()});
						const auto muted = note.value("mutedArticulations", std::vector<std::string>());
						rml += element("articulation-item attribute", items.back(), "note", row,
								   std::find(muted.begin(), muted.end(), name) != muted.end()) +
							end;
					}
					continue;
				}
				std::vector<std::pair<int64_t, const Json*>> group; // the part's directions of the group
				for (const Json& event : part.json.at("controllers"))
					if (event.at("type") == "articulation")
						if (const Json* other = articulationOf(*map, event.value("articulation", std::string()));
							other != nullptr && other->at("type") == "direction" &&
							other->at("group") == articulation.at("group"))
							group.emplace_back(event.at("position").get<int64_t>(), &event);
				std::stable_sort(
					group.begin(), group.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
				for (size_t i = 0; i < group.size(); ++i)
				{
					const Json& event = *group[i].second;
					if (event.at("articulation") != name)
						continue;
					// A muted direction ends no direction before it, as in playback (#1762, #1799): one that plays
					// lasts until the next one of its group that isn't muted, a muted one until the next one.
					const bool reset = event.value("reset", false);
					const bool muted = event.value("muted", false);
					const int64_t start = part.start + group[i].first;
					int64_t until = part.end;
					size_t next = i + 1;
					while (!muted && next < group.size() && group[next].second->value("muted", false))
						++next;
					if (reset)
						until = start;
					else if (next < group.size())
						until = part.start + group[next].first;
					const uint64_t id = event.at("id").get<uint64_t>();
					items.push_back({part.id, id, start, until, 0.0, 0, part.editable,
						m_controllerSelection.count({part.id, id}) != 0, std::string()});
					rml += element(reset ? "articulation-item direction reset" : "articulation-item direction",
							   items.back(), "controller", row, muted) +
						end;
				}
			}
		};
		// A row per articulation (p. 1287), or per collapsed group where its first articulation's row would be.
		const std::set<int> collapsed = collapsedGroups();
		std::set<int> done;
		for (size_t row = 0; row < articulations.size(); ++row)
		{
			const int group = articulations.at(row).at("group").get<int>();
			if (collapsed.count(group) == 0)
			{
				rml += R"(<div class="articulation-row" articulation-row=")" + std::to_string(row) + R"(">)";
				articulationItems(row, false);
				rml += "</div>";
			}
			else if (done.insert(group).second)
			{
				rml +=
					R"(<div class="articulation-row collapsed" articulation-group=")" + std::to_string(group) + R"(">)";
				for (size_t each = row; each < articulations.size(); ++each)
					if (articulations.at(each).at("group") == group)
						articulationItems(each, true);
				rml += "</div>";
			}
		}
		return rml;
	}

	// Adding articulations on the lane (pp. 1288-1289): the draw tool adds a direction at the quantize grid's position
	// pressed, or the attribute to the notes that sound there and started last (a chord), in place of their attribute
	// of the same group; on a direction or attribute it removes it, as the erase tool does. The object selection tool
	// selects (pp. 1289-1290).
	void ControllerLanes::pressArticulation(Rml::Event& event)
	{
		Rml::Element* target = event.GetTargetElement();
		const Json* map = laneMap();
		if (map == nullptr)
			return;
		// An articulation's item, or its row; a collapsed group's row has none of its own.
		const Rml::Element* row = withAttribute(target, "articulation-row", m_root.get());
		const Rml::Element* item =
			row != nullptr && (row->HasAttribute("controller") || row->HasAttribute("note")) ? row : nullptr;
		if (m_tool == "objectSelection")
		{
			selectArticulation(item, event.GetParameter("shift_key", 0) != 0 || m_ctrl);
			return;
		}
		if (m_tool == "mute")
		{
			muteArticulation(item);
			return;
		}
		if (row == nullptr || (m_tool != "draw" && m_tool != "erase"))
			return;
		const auto index = static_cast<size_t>(std::stoul(attribute(*row, "articulation-row")));
		const Json& articulations = map->at("articulations");
		if (index >= articulations.size())
			return;
		const Json& articulation = articulations.at(index);
		const std::string name = articulation.at("name").get<std::string>();
		const bool direction = articulation.at("type") == "direction";
		if (item != nullptr)
		{
			const uint64_t part = idAttribute(*item, "part");
			const uint64_t id = idAttribute(*item, direction ? "controller" : "note");
			const auto found = m_partIndex.find(part);
			if (found == m_partIndex.end() || !m_parts[found->second].editable)
				return;
			if (direction)
			{
				edit(m_strings.text("undo.removeArticulation"),
					Json::array({{{"command", "controller.remove"},
						{"parameters", {{"part", part}, {"controllers", Json::array({id})}}}}}));
				return;
			}
			for (const Json& note : m_parts[found->second].json.at("notes"))
				if (note.at("id") == id)
				{
					auto names = note.value("articulations", std::vector<std::string>());
					names.erase(std::remove(names.begin(), names.end(), name), names.end());
					const Json change = {{"id", id}, {"articulations", names}};
					edit(m_strings.text("undo.removeArticulation"),
						Json::array({{{"command", "note.set"},
							{"parameters", {{"part", part}, {"notes", Json::array({change})}}}}}));
				}
			return;
		}
		if (m_tool != "draw")
			return;
		if (direction)
		{
			const int64_t position = snap(m_pressedAt.first, m_snapOff);
			if (const Part* part = partAt(position, map))
			{
				// Nothing where the row's direction already starts, as a click left of its bar can snap there (#1498).
				const Json& controllers = part->json.at("controllers");
				if (std::any_of(controllers.begin(), controllers.end(),
						[&](const Json& each)
						{
							return each.at("type") == "articulation" &&
								each.value("articulation", std::string()) == name &&
								each.at("position") == position - part->start;
						}))
					return;
				const Json added = {
					{"position", position - part->start}, {"type", "articulation"}, {"articulation", name}};
				edit(m_strings.text("undo.addArticulation"),
					Json::array({{{"command", "controller.add"},
						{"parameters", {{"part", part->id}, {"controllers", Json::array({added})}}}}}));
			}
			return;
		}
		// The notes that sound where the press is, of those the ones that start last, in the parts of the map's tracks.
		std::vector<std::pair<const Part*, const Json*>> notes;
		std::optional<int64_t> latest;
		for (const Part& part : m_parts)
			for (const Json& note : part.json.at("notes"))
			{
				const int64_t start = part.start + note.at("position").get<int64_t>();
				if (!part.editable || part.map != map->at("id") || static_cast<double>(start) > m_pressedAt.first ||
					static_cast<double>(start + note.at("length").get<int64_t>()) <= m_pressedAt.first ||
					(latest && start < *latest))
					continue;
				if (latest && start > *latest)
					notes.clear();
				latest = start;
				notes.emplace_back(&part, &note);
			}
		std::map<uint64_t, Json> changes;
		for (const auto& [part, note] : notes)
		{
			// One attribute of each group (p. 1279): the new one takes the place of its group's.
			std::vector<std::string> names;
			for (const std::string& each : note->value("articulations", std::vector<std::string>()))
				if (const Json* other = articulationOf(*map, each); other == nullptr ||
					other->at("type") != "attribute" || other->at("group") != articulation.at("group"))
					names.push_back(each);
			names.push_back(name);
			changes[part->id].push_back({{"id", note->at("id")}, {"articulations", names}});
		}
		Json commands = Json::array();
		for (auto& [part, items] : changes)
			commands.push_back({{"command", "note.set"}, {"parameters", {{"part", part}, {"notes", items}}}});
		edit(m_strings.text("undo.changeNotes"), std::move(commands));
	}

	// The object selection tool on the lane (p. 1289): a click selects the direction pressed, or the note of the
	// attribute pressed with that attribute (the selection entry's articulations, #1688), and nothing else; Shift or
	// Ctrl (Cmd) adds or removes it. A click beside them deselects.
	void ControllerLanes::selectArticulation(const Rml::Element* item, bool add)
	{
		Json notes = add ? m_view.value("selection", Json::array()) : Json::array();
		Json controllers = add ? m_view.value("controllerSelection", Json::array()) : Json::array();
		if (item == nullptr)
		{
			if (!add)
				setView({{"selection", notes}, {"controllerSelection", controllers}});
			return;
		}
		const uint64_t part = idAttribute(*item, "part");
		const auto found = m_partIndex.find(part);
		if (found == m_partIndex.end() || !m_parts[found->second].editable)
			return;
		if (item->HasAttribute("controller"))
		{
			const uint64_t id = idAttribute(*item, "controller");
			const auto selected = std::find_if(controllers.begin(), controllers.end(),
				[&](const Json& each) { return each.at("part") == part && each.at("controller") == id; });
			if (selected != controllers.end())
				controllers.erase(selected);
			else
				controllers.push_back({{"part", part}, {"controller", id}});
			setView({{"selection", notes}, {"controllerSelection", controllers}});
			return;
		}
		// The attribute pressed (p. 1289): Shift adds or removes it, and its note stays selected while one of its
		// attributes is. A note selected elsewhere has all its attributes selected: Shift removes the one pressed from
		// them (#1688).
		const Json* map = laneMap();
		const auto row = static_cast<size_t>(std::stoul(attribute(*item, "articulation-row")));
		if (map == nullptr || row >= map->at("articulations").size())
			return;
		const std::string name = map->at("articulations").at(row).at("name").get<std::string>();
		const uint64_t id = idAttribute(*item, "note");
		const auto entry = std::find_if(notes.begin(), notes.end(),
			[&](const Json& each) { return each.at("part") == part && each.at("note") == id; });
		if (entry == notes.end())
		{
			notes.push_back({{"part", part}, {"note", id}, {"articulations", {name}}});
		}
		else
		{
			std::set<std::string> names;
			if (entry->contains("articulations"))
				names = entry->at("articulations").get<std::set<std::string>>();
			else
				for (const Json& note : m_parts[found->second].json.at("notes"))
					if (note.at("id") == id)
						for (const std::string& each : note.value("articulations", std::vector<std::string>()))
							if (const Json* articulation = articulationOf(*map, each);
								articulation != nullptr && articulation->at("type") == "attribute")
								names.insert(each);
			if (names.erase(name) == 0)
				names.insert(name);
			if (names.empty())
				notes.erase(entry);
			else
				(*entry)["articulations"] = names;
		}
		setView({{"selection", notes}, {"controllerSelection", controllers}});
	}

	// Adding dynamics (p. 1177): mf, whose triangle then chooses another symbol. A SysEx event starts empty, as the
	// list editor's do. Nothing where one starts already.
	void ControllerLanes::addSymbol(const Lane& lane)
	{
		const int64_t position = snap(m_pressedAt.first, m_snapOff);
		const Part* part = partAt(position);
		if (part == nullptr)
			return;
		const std::vector<Item> events = items(lane);
		if (std::any_of(events.begin(), events.end(),
				[&](const Item& each) { return each.part == part->id && each.start == position; }))
			return;
		Json added = {{"position", position - part->start}, {"type", lane.type}};
		if (lane.type == "dynamics")
			added["dynamics"] = "mf";
		else
			added["data"] = {0xF0, 0xF7};
		edit(m_strings.text("undo.addControllers"),
			Json::array({{{"command", "controller.add"},
				{"parameters", {{"part", part->id}, {"controllers", Json::array({added})}}}}}));
	}

	// Relative to the symbols the engine has, not to those shown: quick turns of the wheel and the OS's key repeats
	// come faster than the project read that shows the last step, as in KeyEditor::transpose (#2109).
	void ControllerLanes::moveDynamics(const Item& pressed, int steps)
	{
		std::map<uint64_t, Json> changes;
		for (const Item& each : items({"dynamics", 0}))
		{
			if (!each.editable ||
				(pressed.selected ? !each.selected : each.part != pressed.part || each.id != pressed.id))
				continue;
			changes[each.part].push_back({{"id", each.id}, {"dynamicsSteps", steps}});
		}
		Json commands = Json::array();
		for (auto& [part, events] : changes)
			commands.push_back(
				{{"command", "controller.set"}, {"parameters", {{"part", part}, {"controllers", events}}}});
		edit(m_strings.text("undo.changeControllers"), std::move(commands));
	}

	bool ControllerLanes::stepDynamics(int steps)
	{
		const Lane* lane = keyLane();
		if (lane == nullptr || lane->type != "dynamics")
			return false;
		for (const Item& each : items(*lane))
			if (each.selected && each.editable)
			{
				moveDynamics(each, steps);
				break;
			}
		return true;
	}

	std::optional<ControllerLanes::Item> ControllerLanes::dynamicsAt(Rml::Element* element) const
	{
		const std::optional<size_t> lane = laneAt(element);
		const Rml::Element* event = withAttribute(element, "controller", m_root.get());
		if (!lane || event == nullptr || m_lanes[*lane].type != "dynamics")
			return std::nullopt;
		for (const Item& each : items(m_lanes[*lane]))
			if (each.editable && each.part == idAttribute(*event, "part") &&
				each.id == idAttribute(*event, "controller"))
				return each;
		return std::nullopt;
	}

	// The mute tool on a controller lane (#2454, p. 1255): toggles the mute of the events named, the events of several
	// parts in one undo step named as controller.set's, as the list editor's mute tool does.
	void ControllerLanes::muteControllers(const std::vector<Item>& targets)
	{
		std::map<uint64_t, Json> changes;
		for (const Item& item : targets)
			if (item.editable)
				changes[item.part].push_back({{"id", item.id}, {"muted", !item.muted}});
		Json commands = Json::array();
		for (auto& [part, items] : changes)
			commands.push_back(
				{{"command", "controller.set"}, {"parameters", {{"part", part}, {"controllers", items}}}});
		edit(m_strings.text("undo.changeControllers"), std::move(commands));
	}

	// The mute tool on the lane (#1684, p. 1289): a click on a direction or an attribute mutes it, or unmutes it.
	void ControllerLanes::muteArticulation(const Rml::Element* item)
	{
		const Json* map = laneMap();
		const auto found = item != nullptr ? m_partIndex.find(idAttribute(*item, "part")) : m_partIndex.end();
		if (map == nullptr || found == m_partIndex.end() || !m_parts[found->second].editable)
			return;
		const Part& part = m_parts[found->second];
		if (item->HasAttribute("controller"))
		{
			const uint64_t id = idAttribute(*item, "controller");
			for (const Json& event : part.json.at("controllers"))
				if (event.at("id") == id)
				{
					const bool mutes = !event.value("muted", false);
					const Json change = {{"id", id}, {"muted", mutes}};
					edit(m_strings.text(mutes ? "undo.muteArticulation" : "undo.unmuteArticulation"),
						Json::array({{{"command", "controller.set"},
							{"parameters", {{"part", part.id}, {"controllers", Json::array({change})}}}}}));
				}
			return;
		}
		const auto row = static_cast<size_t>(std::stoul(attribute(*item, "articulation-row")));
		if (row >= map->at("articulations").size())
			return;
		const std::string name = map->at("articulations").at(row).at("name").get<std::string>();
		const uint64_t id = idAttribute(*item, "note");
		for (const Json& note : part.json.at("notes"))
			if (note.at("id") == id)
			{
				auto muted = note.value("mutedArticulations", std::vector<std::string>());
				const auto was = std::find(muted.begin(), muted.end(), name);
				const bool mutes = was == muted.end();
				if (mutes)
					muted.push_back(name);
				else
					muted.erase(was);
				const Json change = {{"id", id}, {"mutedArticulations", muted}};
				edit(m_strings.text(mutes ? "undo.muteArticulation" : "undo.unmuteArticulation"),
					Json::array({{{"command", "note.set"},
						{"parameters", {{"part", part.id}, {"notes", Json::array({change})}}}}}));
			}
	}

	bool ControllerLanes::attributeSelected(uint64_t part, uint64_t note, const std::string& name) const
	{
		if (!noteSelected(part, note))
			return false;
		const auto names = m_attributeSelection.find({part, note});
		return names == m_attributeSelection.end() || names->second.count(name) != 0;
	}

	void ControllerLanes::directionMenu(const Rml::Element* direction)
	{
		// Only a direction of an editable part: the others have no event pop-up menu. Its Reset is checked on a reset.
		m_menuDirection.reset();
		bool reset = false;
		if (direction != nullptr && direction->HasAttribute("controller"))
			if (const auto found = m_partIndex.find(idAttribute(*direction, "part"));
				found != m_partIndex.end() && m_parts[found->second].editable)
			{
				m_menuDirection.emplace(found->first, idAttribute(*direction, "controller"));
				for (const Json& event : m_parts[found->second].json.at("controllers"))
					if (event.at("id") == m_menuDirection->second)
						reset = event.value("reset", false);
			}
		Rml::Element* menu = m_menus.size() > 4 ? m_menus[4].get() : nullptr;
		if (Rml::Element* item = menu != nullptr ? menu->QuerySelector("menuitem") : nullptr)
		{
			if (reset && !item->HasAttribute("checked"))
				item->SetAttribute("checked", "");
			else if (!reset && item->HasAttribute("checked"))
				item->RemoveAttribute("checked");
		}
	}

	void ControllerLanes::articulationControl(const std::string& action)
	{
		if (action == "collapseGroups" || action == "expandGroups")
		{
			std::set<int> groups;
			if (const Json* map = laneMap(); map != nullptr && action == "collapseGroups")
				for (size_t group = 0; group < map->at("groups").size(); ++group)
					groups.insert(static_cast<int>(group));
			setCollapsedGroups(groups);
		}
		else if (action == "soundSlots")
		{
			setView({{"soundSlotsLane", !m_view.value("soundSlotsLane", true)}});
		}
	}

	void ControllerLanes::focusLane(std::optional<size_t> lane)
	{
		// The note lanes' keys are the notes', as in the note display.
		m_keyLane = lane && *lane < m_lanes.size() && !isNoteLane(m_lanes[*lane].type) ? lane : std::nullopt;
		if (Rml::Element* root = m_root.get(); root != nullptr && m_keyLane)
		{
			// The root, as the lane's elements can go with the next render.
			root->Focus();
			m_focused = true; // no Focus event comes when an element in the root had the focus
		}
		showKeyLane();
	}

	void ControllerLanes::showKeyLane()
	{
		const Rml::Element* list =
			m_root.get() != nullptr ? m_root.get()->QuerySelector(".controller-lane-list") : nullptr;
		for (int i = 0; list != nullptr && i < list->GetNumChildren(); ++i)
		{
			Rml::Element* lane = list->GetChild(i);
			const bool focused = m_focused && m_keyLane && *m_keyLane == static_cast<size_t>(i);
			if (lane->IsClassSet("focused") != focused)
				lane->SetClass("focused", focused);
		}
	}

	Json ControllerLanes::articulationRemovals() const
	{
		Json commands = Json::array();
		const Json* map = laneMap();
		if (map == nullptr)
			return commands;
		std::map<uint64_t, Json> directions;
		for (const Item& item : items({"articulations", 0}))
			if (item.selected && item.editable)
				directions[item.part].push_back(item.id);
		for (auto& [part, ids] : directions)
			commands.push_back(
				{{"command", "controller.remove"}, {"parameters", {{"part", part}, {"controllers", ids}}}});
		for (const Part& part : m_parts)
		{
			if (!part.editable || part.map != map->at("id"))
				continue;
			Json changes = Json::array();
			for (const Json& note : part.json.at("notes"))
			{
				const auto id = note.at("id").get<uint64_t>();
				const auto names = note.value("articulations", std::vector<std::string>());
				std::vector<std::string> kept;
				for (const std::string& name : names)
					if (const Json* articulation = articulationOf(*map, name); articulation == nullptr ||
						articulation->at("type") != "attribute" || !attributeSelected(part.id, id, name))
						kept.push_back(name);
				if (kept.size() != names.size())
					changes.push_back({{"id", id}, {"articulations", kept}});
			}
			if (!changes.empty())
				commands.push_back({{"command", "note.set"}, {"parameters", {{"part", part.id}, {"notes", changes}}}});
		}
		return commands;
	}
}
