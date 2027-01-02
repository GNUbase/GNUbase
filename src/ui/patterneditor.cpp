// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/patterneditor.h"

#include "engine/midi/chords.h"
#include "engine/midi/quantizesettings.h"
#include "ui/cursors.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlInput.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <optional>
#include <utility>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		constexpr std::array<Rml::EventId, 6> g_events = {Rml::EventId::Mousedown, Rml::EventId::Mousemove,
			Rml::EventId::Click, Rml::EventId::Dblclick, Rml::EventId::Keydown, Rml::EventId::Change};

		constexpr std::array<std::pair<const char*, const char*>, 3> g_modes = {{
			{"drum", "pattern.modeDrum"},
			{"mono", "pattern.modeMono"},
			{"poly", "pattern.modePoly"},
		}};

		constexpr std::array<std::pair<const char*, const char*>, 2> g_tools = {{
			{"select", "pattern.toolSelect"},
			{"draw", "pattern.toolDraw"},
		}};

		constexpr std::array<std::pair<const char*, const char*>, 3> g_directions = {{
			{"forward", "pattern.forward"},
			{"backward", "pattern.backward"},
			{"alternating", "pattern.alternating"},
		}};

		// The instruments of drum Randomization (p. 906), as pattern.generate names them and their text ids.
		constexpr std::array<std::pair<const char*, const char*>, 8> g_instruments = {{
			{"kick", "pattern.instrumentKick"},
			{"snare", "pattern.instrumentSnare"},
			{"lowTom", "pattern.instrumentLowTom"},
			{"midTom", "pattern.instrumentMidTom"},
			{"highTom", "pattern.instrumentHighTom"},
			{"cymbal", "pattern.instrumentCymbal"},
			{"openHiHat", "pattern.instrumentOpenHiHat"},
			{"closedHiHat", "pattern.instrumentClosedHiHat"},
		}};

		// The predefined melodic shapes (pp. 908-909), as pattern.generate names them and their text ids.
		constexpr std::array<std::pair<const char*, const char*>, 8> g_shapes = {{
			{"up", "pattern.shapeUp"},
			{"down", "pattern.shapeDown"},
			{"upDown", "pattern.shapeUpDown"},
			{"downUp", "pattern.shapeDownUp"},
			{"zigzag", "pattern.shapeZigzag"},
			{"steps", "pattern.shapeSteps"},
			{"peak", "pattern.shapePeak"},
			{"valley", "pattern.shapeValley"},
		}};

		constexpr std::array<int, 9> g_lengths = {4, 8, 12, 16, 24, 32, 48, 64, 128};
		constexpr std::array<const char*, 10> g_resolutions = {
			"1/4", "1/8", "1/16", "1/32", "1/64", "1/8T", "1/16T", "1/32T", "1/8.", "1/16."};

		// The parameter lane's parameters (p. 929), with their ranges.
		struct Parameter
		{
			const char* name;
			const char* labelId;
			double low;
			double high;
			double fallback;
			bool whole;
		};

		constexpr std::array<Parameter, 6> g_parameters = {{
			{"velocity", "pattern.velocity", 1.0, 127.0, 100.0, true},
			{"repeats", "pattern.repeats", 1.0, 10.0, 1.0, true},
			{"offset", "pattern.offset", -0.5, 0.5, 0.0, false},
			{"probability", "pattern.probability", 0.0, 1.0, 1.0, false},
			{"velocityVariance", "pattern.velocityVariance", 0.0, 1.0, 0.0, false},
			{"gate", "pattern.gate", 0.01, 1.0, 1.0, false},
		}};

		// Melodic mode shows at least these pitches, C2 to C4.
		constexpr int g_lowestRow = 48;
		constexpr int g_highestRow = 72;

		const Parameter& parameterOf(const std::string& name)
		{
			for (const Parameter& parameter : g_parameters)
				if (name == parameter.name)
					return parameter;
			return g_parameters.front();
		}

		size_t parameterIndexOf(const std::string& name)
		{
			for (size_t i = 0; i < g_parameters.size(); ++i)
				if (name == g_parameters.at(i).name)
					return i;
			return 0;
		}

		int wrapIndex(int index, int length)
		{
			return length <= 0 ? 0 : ((index % length) + length) % length;
		}

		std::string encode(const std::string& text)
		{
			return Rml::StringUtilities::EncodeRml(text);
		}

		std::string attribute(const Rml::Element& element, const char* name)
		{
			return element.GetAttribute<Rml::String>(name, "");
		}

		// The number in the attribute of the element or its closest parent that has it, up to stop.
		std::optional<int> numberOf(Rml::Element* element, const char* name, const Rml::Element* stop)
		{
			for (; element != nullptr && element != stop; element = element->GetParentNode())
				if (element->HasAttribute(name))
					return std::stoi(attribute(*element, name));
			return std::nullopt;
		}

		bool within(Rml::Element* element, const char* name, const Rml::Element* stop)
		{
			for (; element != nullptr && element != stop; element = element->GetParentNode())
				if (element->IsClassSet(name))
					return true;
			return false;
		}

		void setChecked(Rml::Element& item, bool checked)
		{
			if (checked && !item.HasAttribute("checked"))
				item.SetAttribute("checked", "");
			else if (!checked && item.HasAttribute("checked"))
				item.RemoveAttribute("checked");
		}

		std::string button(const std::string& classes, const std::string& attributes, const std::string& title,
			const std::string& label, bool checked = false)
		{
			return R"(<button class=")" + classes + (checked ? " checked" : "") + "\" " + attributes + R"( title=")" +
				encode(title) + R"(">)" + encode(label) + "</button>";
		}

		// A button whose text is user or engine data, such as a pattern or note value's name.
		std::string userButton(const std::string& classes, const std::string& attributes, const std::string& title,
			const std::string& label, bool checked = false)
		{
			return R"(<button class=")" + classes + (checked ? " checked" : "") + "\" " + attributes + R"( title=")" +
				encode(title) + R"("><span data-i18n-user="">)" + encode(label) + "</span></button>";
		}

		Json newStep(int index)
		{
			return {{"index", index}, {"length", 1}, {"velocity", 100}, {"repeats", 1}, {"offset", 0.0},
				{"probability", 1.0}, {"velocityVariance", 0.0}, {"gate", 1.0}};
		}

		std::string inspectorRow(const std::string& label, const std::string& control)
		{
			return R"(<div class="inspector-row"><span class="inspector-label">)" + encode(label) + "</span>" +
				control + "</div>";
		}

		std::string valueFieldControl(
			const std::string& label, const std::string& setting, int value, int low, int high)
		{
			return R"(<valuefield pattern-setting=")" + setting + R"(" min=")" + std::to_string(low) + R"(" max=")" +
				std::to_string(high) + R"(" step="1" decimals="0" value=")" + std::to_string(value) + R"(" title=")" +
				encode(label) + R"("/>)";
		}

		std::string fieldRow(const std::string& label, const std::string& setting, int value, int low, int high)
		{
			return inspectorRow(label, valueFieldControl(label, setting, value, low, high));
		}
	}

	PatternEditor::PatternEditor(
		EngineBinding& binding, const StringTable& strings, Rml::Element& root, std::string view)
		: m_binding(binding), m_strings(strings), m_stepOwner(binding.stepOwner("pattern editor")),
		  m_root(root.GetObserverPtr()), m_name(std::move(view))
	{
		for (size_t i = 0; i < g_parameters.size(); ++i)
			m_randomize.at(i) = {g_parameters.at(i).low, g_parameters.at(i).high};
		// The menus go into the body, so that no zone clips them.
		Rml::ElementDocument* document = root.GetOwnerDocument();
		std::string lengths;
		for (const int length : g_lengths)
			lengths += R"(<menuitem type="toggle" length=")" + std::to_string(length) + R"(">)" +
				encode(m_strings.plural("pattern.steps", static_cast<uint64_t>(length))) + "</menuitem>";
		std::string resolutions;
		for (const char* resolution : g_resolutions)
			resolutions += std::string(R"(<menuitem type="toggle" resolution=")") + resolution +
				R"(" data-i18n-user="">)" + resolution + "</menuitem>";
		std::string directions;
		for (const auto& [direction, labelId] : g_directions)
			directions += std::string(R"(<menuitem type="toggle" direction=")") + direction + R"(">)" +
				encode(m_strings.text(labelId)) + "</menuitem>";
		for (const std::string& rml :
			{std::string(R"(<menu id="pattern-menu"/>)"), R"(<menu id="pattern-length-menu">)" + lengths + "</menu>",
				R"(<menu id="pattern-resolution-menu">)" + resolutions + "</menu>",
				R"(<menu id="pattern-direction-menu">)" + directions + "</menu>",
				std::string(R"(<menu id="pattern-lane-menu"/>)"), std::string(R"(<menu id="pattern-step-menu"/>)")})
		{
			const Rml::ElementPtr holder = document->CreateElement("div");
			holder->SetInnerRML(rml);
			Rml::Element* menu = document->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
			menu->AddEventListener(Rml::EventId::Click, this);
			m_menus.push_back(menu->GetObserverPtr());
		}
		root.SetAttribute("focuszone", "patternEditor"); // the keys act on the editor while it has the focus
		for (const Rml::EventId event : g_events)
			root.AddEventListener(event, this);
		root.AddEventListener(Rml::EventId::Blur, this, true); // blur doesn't bubble
		// Modifier keys going down and up anywhere in the window change the pointer while the mouse rests (#1857).
		document->AddEventListener(Rml::EventId::Keydown, this);
		document->AddEventListener(Rml::EventId::Keyup, this);
		m_keys = document->GetObserverPtr();
	}

	PatternEditor::~PatternEditor()
	{
		listen(false);
		if (Rml::Element* root = m_root.get())
		{
			for (const Rml::EventId event : g_events)
				root->RemoveEventListener(event, this);
			root->RemoveEventListener(Rml::EventId::Blur, this, true);
		}
		if (Rml::Element* document = m_keys.get())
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

	void PatternEditor::show(const Json& project, const Json& view, uint64_t read)
	{
		m_project = project;
		m_read = read;
		m_part = view.value("activePart", uint64_t{0});
		m_stepInput = view.value("stepInput", false);
		m_stepPosition = static_cast<int>(view.value("stepPosition", int64_t{0}));
		// A gesture going on keeps its own copy of the pattern, which its release sends.
		m_stale = m_gesture != Gesture::None;
		if (!m_stale)
			load();
	}

	void PatternEditor::load()
	{
		m_pattern = nullptr;
		uint64_t pattern = 0;
		for (const Json& part : m_project.value("midiParts", Json::array()))
			if (part.at("id") == m_part)
				pattern = part.value("pattern", uint64_t{0});
		for (const Json& each : m_project.value("patterns", Json::array()))
			if (each.at("id") == pattern)
				m_pattern = each;
		// While a mode switch or a shorter Number of Steps is out, the project shows as it is: the new mode or length
		// without the lanes it brings would show them wrong (#1532).
		if (behind() && !waiting())
			for (const auto& [key, value] : m_sent.items())
				if (key != "pattern")
					m_pattern[key] = value;
		if (m_pattern.is_object() && lane(m_lane) == nullptr)
			m_lane = m_pattern.at("lanes").empty() ? -1 : m_pattern.at("lanes").at(0).at("pitch").get<int>();
		if (m_pattern.is_object() && m_stepInput)
			m_stepPosition = wrapIndex(m_stepPosition, m_pattern.at("length").get<int>());
		if (m_renaming >= 0 && lane(m_renaming) == nullptr)
			m_renaming = -1;
		// The selection keeps only the steps the pattern shown has: a mode switch, a shorter Number of Steps, an undo
		// or a script may have taken some (#1615). Another part or pattern shown starts without one (#1693), and so
		// does another Step Resolution that doubleLength() or set() didn't send: an undo of Double Step Resolution
		// moves the steps back but not the selection (#1753).
		std::tuple<uint64_t, uint64_t, std::string> shown{m_part, pattern, ""};
		if (m_pattern.is_object())
			std::get<2>(shown) = m_pattern.value("resolution", "");
		if (shown != m_shown)
			m_selection.clear();
		m_shown = shown;
		for (auto it = m_selection.begin(); it != m_selection.end();)
			it = step(it->first, it->second) == nullptr ? m_selection.erase(it) : std::next(it);
		render();
	}

	std::vector<int> PatternEditor::rows() const
	{
		std::vector<int> pitches;
		if (!m_pattern.is_object())
			return pitches;
		const Json& lanes = m_pattern.at("lanes");
		if (m_pattern.at("mode") == "drum")
		{
			for (const Json& each : lanes)
				pitches.push_back(each.at("pitch").get<int>());
			return pitches;
		}
		// Melodic mode: a row per pitch, from the top, the lanes' and C2 to C4.
		int low = g_lowestRow;
		int high = g_highestRow;
		for (const Json& each : lanes)
		{
			low = std::min(low, each.at("pitch").get<int>());
			high = std::max(high, each.at("pitch").get<int>());
		}
		for (int pitch = high; pitch >= low; --pitch)
			pitches.push_back(pitch);
		return pitches;
	}

	int PatternEditor::rowOf(int pitch) const
	{
		const std::vector<int> pitches = rows();
		const auto found = std::find(pitches.begin(), pitches.end(), pitch);
		return found != pitches.end() ? static_cast<int>(found - pitches.begin()) : -1;
	}

	Json* PatternEditor::lane(int pitch)
	{
		if (!m_pattern.is_object())
			return nullptr;
		for (Json& each : m_pattern.at("lanes"))
			if (each.at("pitch") == pitch)
				return &each;
		return nullptr;
	}

	const Json* PatternEditor::lane(int pitch) const
	{
		if (!m_pattern.is_object())
			return nullptr;
		for (const Json& each : m_pattern.at("lanes"))
			if (each.at("pitch") == pitch)
				return &each;
		return nullptr;
	}

	int PatternEditor::laneLength(int pitch) const
	{
		if (!m_pattern.is_object())
			return 0;
		for (const Json& each : m_pattern.at("lanes"))
			if (each.at("pitch") == pitch && each.value("length", 0) > 0)
				return each.at("length").get<int>();
		return m_pattern.at("length").get<int>();
	}

	const Json* PatternEditor::step(int pitch, int index, bool covering) const
	{
		const Json* found = lane(pitch);
		if (found == nullptr)
			return nullptr;
		const int length = laneLength(pitch);
		for (const Json& each : found->at("steps"))
		{
			const int start = each.at("index").get<int>();
			const int span = each.value("length", 1);
			if (start == index || (covering && ((index - start + length) % length) < span))
				return &each;
		}
		return nullptr;
	}

	void PatternEditor::addStep(int pitch, int index)
	{
		if (step(pitch, index, true) != nullptr)
			return;
		const auto insert = [this](int on, Json one)
		{
			if (lane(on) == nullptr)
				m_pattern.at("lanes").push_back({{"pitch", on}, {"steps", Json::array()}});
			m_edited.insert(on);
			Json& steps = lane(on)->at("steps");
			steps.push_back(std::move(one));
			std::sort(steps.begin(), steps.end(),
				[](const Json& a, const Json& b) { return a.at("index").get<int>() < b.at("index").get<int>(); });
		};
		Json added = newStep(index);
		// Mono mode plays one step at a time (p. 913): a step at the same position on another lane goes, and the
		// steps tied to it move to the new pitch from the position clicked, all of them at the tie's start.
		std::vector<int> pitches;
		if (m_pattern.at("mode") == "mono")
			for (const Json& each : m_pattern.at("lanes"))
				pitches.push_back(each.at("pitch").get<int>());
		for (const int other : pitches)
			if (const Json* covering = step(other, index, true); covering != nullptr)
			{
				const Json tied = *covering;
				const int start = tied.at("index").get<int>();
				const int span = tied.value("length", 1);
				const int length = std::max(laneLength(other), 1);
				const int into = (((index - start) % length) + length) % length;
				removeStep(other, start);
				if (into > 0)
				{
					Json kept = tied;
					kept["length"] = into;
					insert(other, std::move(kept));
				}
				if (span > 1)
				{
					added = tied;
					added["index"] = index;
					added["length"] = span - into;
				}
				break;
			}
		insert(pitch, std::move(added));
		m_changed = true;
	}

	void PatternEditor::removeStep(int pitch, int index)
	{
		Json* found = lane(pitch);
		if (found == nullptr)
			return;
		Json& steps = found->at("steps");
		const auto erased =
			std::remove_if(steps.begin(), steps.end(), [index](const Json& each) { return each.at("index") == index; });
		m_changed = m_changed || erased != steps.end();
		if (erased != steps.end())
			m_edited.insert(pitch);
		steps.erase(erased, steps.end());
		m_selection.erase({pitch, index});
	}

	std::optional<int> PatternEditor::placeStep(int pitch, int index, Json step, bool wrap)
	{
		if (!m_pattern.is_object() || pitch < 0 || pitch > 127)
			return std::nullopt;
		const int length = laneLength(pitch);
		if (length <= 0)
			return std::nullopt;
		if (index < 0 || index >= length)
		{
			if (!wrap)
				return std::nullopt;
			index = wrapIndex(index, length);
		}
		const int span = std::clamp(step.value("length", 1), 1, length);
		step["index"] = index;
		step["length"] = span;
		const bool mono = m_pattern.at("mode") == "mono";
		// The steps the placed one covers go, on every lane in mono mode.
		for (Json& each : m_pattern.at("lanes"))
		{
			const int onPitch = each.at("pitch").get<int>();
			if (!mono && onPitch != pitch)
				continue;
			const int laneLen = std::max(laneLength(onPitch), 1);
			Json steps = Json::array();
			bool removed = false;
			for (const Json& one : each.at("steps"))
			{
				const int at = one.at("index").get<int>();
				const int otherSpan = one.value("length", 1);
				bool overlaps = false;
				for (int cell = 0; cell < span && !overlaps; ++cell)
					overlaps = wrapIndex(index + cell - at, laneLen) < otherSpan;
				if (overlaps)
					removed = true;
				else
					steps.push_back(one);
			}
			if (removed)
			{
				each["steps"] = std::move(steps);
				m_edited.insert(onPitch);
			}
		}
		if (lane(pitch) == nullptr)
			m_pattern.at("lanes").push_back({{"pitch", pitch}, {"steps", Json::array()}});
		Json& steps = lane(pitch)->at("steps");
		steps.push_back(std::move(step));
		std::sort(steps.begin(), steps.end(),
			[](const Json& a, const Json& b) { return a.at("index").get<int>() < b.at("index").get<int>(); });
		m_edited.insert(pitch);
		return index;
	}

	void PatternEditor::setValue(int index, double value)
	{
		Json* found = nullptr;
		if (Json* each = lane(m_lane))
			for (Json& one : each->at("steps"))
				if (one.at("index") == index)
					found = &one;
		if (found == nullptr)
			return;
		const Parameter& parameter = parameterOf(m_parameter);
		double set = parameter.low + (std::clamp(value, 0.0, 1.0) * (parameter.high - parameter.low));
		if (parameter.whole)
		{
			(*found)[parameter.name] = static_cast<int>(std::lround(set));
		}
		else
		{
			set = std::round(set * 100.0) / 100.0;
			(*found)[parameter.name] = std::clamp(set, parameter.low, parameter.high);
		}
		m_changed = true;
		m_edited.insert(m_lane);
	}

	bool PatternEditor::behind() const
	{
		return m_sent.is_object() && m_pattern.is_object() && m_sent.at("pattern") == m_pattern.at("id") &&
			(m_answered == 0 || m_read < m_answered);
	}

	void PatternEditor::takeOtherLanes()
	{
		if (behind())
			return; // the lanes are newer than that project's
		for (const Json& each : m_project.value("patterns", Json::array()))
		{
			if (each.at("id") != m_pattern.at("id"))
				continue;
			Json lanes = each.at("lanes");
			for (const int pitch : m_edited)
			{
				const Json* edited = lane(pitch);
				if (edited == nullptr)
					continue;
				const auto same = std::find_if(
					lanes.begin(), lanes.end(), [pitch](const Json& one) { return one.at("pitch") == pitch; });
				if (same != lanes.end())
					*same = *edited;
				else
					lanes.push_back(*edited);
			}
			m_pattern["lanes"] = std::move(lanes);
		}
	}

	bool PatternEditor::waiting() const
	{
		return m_sent.is_object() && !m_sent.contains("lanes");
	}

	void PatternEditor::sendLanes(const std::string& description, Json changes)
	{
		if (!m_pattern.is_object())
			return;
		for (const auto& [key, value] : changes.items())
			m_pattern[key] = value;
		changes["pattern"] = m_pattern.at("id");
		changes["lanes"] = m_pattern.at("lanes");
		// What the project shown doesn't have yet of the last pattern.set stays, e.g. the length that Double Length
		// sent just before (#1410).
		Json sent = behind() ? m_sent : Json::object();
		sent.update(changes);
		m_sent = std::move(sent);
		m_answered = 0;
		m_binding.send("history.transaction",
			{{"description", description},
				{"commands", Json::array({{{"command", "pattern.set"}, {"parameters", changes}}})}},
			[this, alive = std::weak_ptr<bool>(m_alive), sent = m_sent](const engine::Result& result)
			{
				if (alive.expired() || m_sent != sent)
					return; // another pattern.set went after it
				m_answered = m_binding.handed();
				if (result.ok())
					return;
				// Refused, the copy that was sent goes: the engine's pattern shows again.
				m_sent = nullptr;
				if (m_gesture == Gesture::None)
					load();
				flushEuclidean();
			});
	}

	void PatternEditor::set(Json changes)
	{
		if (!m_pattern.is_object())
			return;
		// A mode switch or a shorter Number of Steps changes the lanes in the engine: until the answer brings them, the
		// editor takes no edit of the steps (#1410). The other changes keep the lanes as they are.
		const bool lanes = !waiting() && (!changes.contains("mode") || changes.at("mode") == m_pattern.at("mode")) &&
			(!changes.contains("length") || changes.at("length") >= m_pattern.at("length"));
		changes["pattern"] = m_pattern.at("id");
		if (changes.contains("resolution") && changes.at("resolution").is_string())
			std::get<2>(m_shown) = changes.at("resolution").get<std::string>(); // the steps keep their selection
		Json sent = behind() ? m_sent : Json::object();
		sent.update(changes);
		if (lanes)
			sent["lanes"] = m_pattern.at("lanes");
		else
			sent.erase("lanes");
		m_sent = std::move(sent);
		m_answered = 0;
		m_binding.send("pattern.set", changes,
			[this, alive = std::weak_ptr<bool>(m_alive), sent = m_sent](const engine::Result& result)
			{
				if (alive.expired() || m_sent != sent)
					return; // another pattern.set went after it
				m_answered = m_binding.handed();
				// The pattern as the engine has it now shows: a mode switch may have cleared its lanes, a shorter
				// Number of Steps dropped steps (#1410). Refused, the engine's pattern shows again.
				m_sent = nullptr;
				if (result.ok())
				{
					m_sent = result.value.at("pattern");
					m_sent["pattern"] = m_sent.at("id");
					m_sent.erase("id");
				}
				if (m_gesture == Gesture::None)
					load();
				flushEuclidean();
			});
	}

	void PatternEditor::tie(bool split)
	{
		for (Json& each : m_pattern.at("lanes"))
		{
			const int pitch = each.at("pitch").get<int>();
			const auto chosen = [&](const Json& one)
			{ return m_selection.empty() || m_selection.count({pitch, one.at("index").get<int>()}) != 0; };
			Json steps = Json::array();
			for (const Json& one : each.at("steps"))
			{
				const int length = one.value("length", 1);
				if (split && length > 1 && chosen(one))
				{
					for (int i = 0; i < length && one.at("index").get<int>() + i < laneLength(pitch); ++i)
					{
						Json part = one;
						part["index"] = one.at("index").get<int>() + i;
						part["length"] = 1;
						steps.push_back(part);
					}
					continue;
				}
				if (!split && !steps.empty() && chosen(one) && chosen(steps.back()) &&
					steps.back().at("index").get<int>() + steps.back().value("length", 1) == one.at("index").get<int>())
				{
					steps.back()["length"] = steps.back().value("length", 1) + length;
					continue;
				}
				steps.push_back(one);
			}
			each["steps"] = std::move(steps);
		}
		m_selection.clear();
		sendLanes(split ? "Split tied steps" : "Tie adjacent steps");
	}

	// Double Length of Pattern (p. 903) repeats the steps of the lanes that follow the pattern's length. Double Step
	// Resolution of Pattern doubles the indexes and lengths of the steps of the lanes that follow its resolution, and
	// the length of those of their own length, so that they play as before; one that can't double keeps the
	// resolution it had as its own. The other lanes loop on their own length or resolution and stay as they are; one
	// of its own resolution that follows the pattern's length gets the length it had as its own.
	void PatternEditor::doubleLength(bool resolution)
	{
		const int length = m_pattern.at("length").get<int>();
		std::optional<engine::midi::NoteValue> value =
			engine::midi::noteValueFromString(m_pattern.at("resolution").get<std::string>());
		if (length * 2 > 128 || !value || (resolution && value->denominator >= 64))
			return;
		Json changes = {{"length", length * 2}};
		if (resolution)
		{
			value->denominator *= 2;
			changes["resolution"] = engine::midi::toString(*value);
		}
		Json lanes = m_pattern.at("lanes");
		std::set<int> doubled; // the pitches of the lanes whose steps' indexes double
		for (Json& each : lanes)
		{
			const int own = each.value("length", 0);
			const bool ownResolution = each.contains("resolution") && !each.at("resolution").is_null();
			if (resolution ? ownResolution : own > 0)
			{
				// A lane of its own resolution that follows the pattern's length keeps the length it had.
				if (resolution && own == 0)
					each["length"] = length;
				continue;
			}
			if (resolution && own * 2 > 128)
			{
				each["resolution"] = m_pattern.at("resolution");
				continue;
			}
			if (resolution)
				doubled.insert(each.at("pitch").get<int>());
			Json steps = Json::array();
			for (const Json& one : each.at("steps"))
			{
				Json moved = one;
				if (resolution)
				{
					moved["index"] = one.at("index").get<int>() * 2;
					moved["length"] = one.value("length", 1) * 2;
					steps.push_back(moved);
					continue;
				}
				steps.push_back(one);
				moved["index"] = one.at("index").get<int>() + length;
				steps.push_back(moved);
			}
			if (own > 0)
				each["length"] = own * 2;
			each["steps"] = std::move(steps);
		}
		changes["lanes"] = std::move(lanes);
		// The selected steps move, and the selection goes along (#1693).
		std::set<std::pair<int, int>> selection;
		for (const auto& [pitch, index] : m_selection)
			selection.insert({pitch, doubled.count(pitch) != 0 ? index * 2 : index});
		m_selection = std::move(selection);
		if (resolution)
			std::get<2>(m_shown) = changes.at("resolution").get<std::string>();
		sendLanes(resolution ? "Double Step Resolution" : "Double Length", std::move(changes));
	}

	void PatternEditor::ProcessEvent(Rml::Event& event)
	{
		Rml::Element* target = event.GetTargetElement();
		if (target == nullptr)
			return;
		switch (event.GetId())
		{
		case Rml::EventId::Mousedown:
		{
			const int button = event.GetParameter("button", 0);
			if (button == 0)
				press(event);
			else if (button == 1)
				contextPress(event);
			break;
		}
		case Rml::EventId::Mousemove:
		{
			// The pointer over the steps: the draw tool's or with Alt, a tie's end or a tie's line to cut.
			if (Rml::Element* root = m_root.get(); root != nullptr && m_gesture == Gesture::None)
			{
				const HeldModifiers keys = heldModifiers(event);
				const auto mouseX = event.GetParameter<float>("mouse_x", 0.0F);
				std::string pointer;
				if (within(target, "pattern-step", root) && (m_tool == "draw" || keys.alt))
				{
					if (tieHandleAt(target, mouseX).first >= 0)
						pointer = "tie";
					else if (tieBoundaryAt(target, mouseX).has_value())
						pointer = "cut";
					else
						pointer = "draw";
				}
				setPointer(*root, pointer);
			}
			drag(event);
			break;
		}
		case Rml::EventId::Mouseup:
			release();
			break;
		case Rml::EventId::Click:
			if (target->GetTagName() == "menuitem")
				choose(*target);
			else
				click(*target);
			break;
		case Rml::EventId::Dblclick:
			// The press of a double click starts a move gesture on a step, which the double click ends when it hasn't
			// moved: the step selection tool's double click adds a step or removes it (p. 924).
			if (m_gesture == Gesture::Move && !m_changed)
			{
				listen(false);
				m_gesture = Gesture::None;
				m_pressPitch = -1;
				m_pressIndex = -1;
			}
			if (const std::optional<int> index = numberOf(target, "index", m_root.get()); m_gesture == Gesture::None &&
				m_tool == "select" && !m_stepInput && index && !waiting() &&
				within(target, "pattern-step", m_root.get()))
			{
				const int pitch = numberOf(target, "pitch", m_root.get()).value_or(-1);
				if (step(pitch, *index, true) != nullptr)
					removeStep(pitch, step(pitch, *index, true)->at("index").get<int>());
				else
					addStep(pitch, *index);
				m_changed = false;
				sendLanes("Edit steps");
				refresh();
			}
			break;
		case Rml::EventId::Keydown:
		case Rml::EventId::Keyup:
		{
			const HeldModifiers keys = heldModifiers(event);
			const auto key = static_cast<Rml::Input::KeyIdentifier>(event.GetParameter<int>("key_identifier", 0));
			const bool fromDocument = event.GetCurrentElement() == m_keys.get();
			// Alt going down or up while the mouse rests, which the document hears from anywhere in the window.
			if (Rml::Element* root = m_root.get();
				root != nullptr && target->GetTagName() != "input" && target->GetTagName() != "valuefield")
				setPointer(*root, m_tool == "draw" || keys.alt ? "draw" : "");
			// Alt pressed or released after the last mouse move during a move gesture copies or moves the steps it
			// says (p. 926). The document hears it too, as the key's focus may have left the editor meanwhile.
			if (m_gesture == Gesture::Move && m_pressPitch >= 0 &&
				(key == Rml::Input::KI_LMENU || key == Rml::Input::KI_RMENU))
			{
				moveSelected(keys.alt, m_dragPitchDelta, m_dragIndexDelta);
				refresh();
			}
			// The keys act on the pattern editor only while it has the focus; the document hears them for the pointer.
			if (event.GetId() == Rml::EventId::Keyup || fromDocument)
				break;
			// The lane's name field: Enter keeps the name, Escape takes it back; it has the other keys itself.
			if (m_renaming >= 0 && target->GetTagName() == "input")
			{
				if (key == Rml::Input::KI_RETURN || key == Rml::Input::KI_NUMPADENTER || key == Rml::Input::KI_ESCAPE)
				{
					finishRename(key != Rml::Input::KI_ESCAPE);
					event.StopPropagation();
				}
				break;
			}
			if (target->GetTagName() == "input" || target->GetTagName() == "valuefield")
				break;
			if (m_stepInput && m_pattern.is_object())
			{
				if (key == Rml::Input::KI_RIGHT || key == Rml::Input::KI_LEFT)
				{
					const int direction = key == Rml::Input::KI_RIGHT ? 1 : -1;
					if (keys.shift)
					{
						if (!waiting())
						{
							const int length = m_pattern.at("length").get<int>();
							const int at = wrapIndex(m_stepPosition + direction, length);
							stepInputClear(at);
							moveStepInputCursor(at);
						}
					}
					else
					{
						m_binding.send("editor.step", {{"editor", m_name}, {"steps", direction}});
					}
					event.StopPropagation();
					break;
				}
				if ((key == Rml::Input::KI_DELETE || key == Rml::Input::KI_BACK) && !waiting())
				{
					stepInputClear(m_stepPosition);
					event.StopPropagation();
					break;
				}
			}
			if ((key == Rml::Input::KI_DELETE || key == Rml::Input::KI_BACK) && canRemove())
			{
				removeSelected();
				event.StopPropagation();
			}
			break;
		}
		case Rml::EventId::Change:
			change(event);
			break;
		case Rml::EventId::Blur:
			if (m_renaming >= 0 && target->GetTagName() == "input")
				finishRename(true);
			break;
		default:
			break;
		}
	}

	void PatternEditor::removeSelected()
	{
		if (!canRemove() || waiting())
			return;
		for (const auto& [pitch, index] : std::set<std::pair<int, int>>(m_selection))
			removeStep(pitch, index);
		m_changed = false;
		sendLanes("Delete steps");
		refresh();
	}

	bool PatternEditor::canEdit(const std::string& command) const
	{
		if (!m_pattern.is_object() || waiting() || m_tool != "select")
			return false;
		if (command == "edit.paste")
			return !m_clipboard.empty();
		if (command == "edit.selectAll" || command == "edit.selectNone")
			return true;
		if (command == "edit.cut" || command == "edit.copy" || command == "edit.duplicate")
			return !m_selection.empty();
		return false;
	}

	void PatternEditor::edit(const std::string& command)
	{
		if (!canEdit(command))
			return;
		if (command == "edit.cut")
		{
			copySelection(true);
		}
		else if (command == "edit.copy")
		{
			copySelection(false);
		}
		else if (command == "edit.paste")
		{
			const std::pair<int, int> at = pasteAnchor();
			pasteSteps(at.first, at.second);
		}
		else if (command == "edit.duplicate")
		{
			duplicateSelection();
		}
		else if (command == "edit.selectAll")
		{
			m_selection.clear();
			for (const Json& each : m_pattern.at("lanes"))
				for (const Json& one : each.at("steps"))
					m_selection.emplace(each.at("pitch").get<int>(), one.at("index").get<int>());
			refresh();
		}
		else if (command == "edit.selectNone")
		{
			m_selection.clear();
			refresh();
		}
	}

	void PatternEditor::press(Rml::Event& event)
	{
		Rml::Element* target = event.GetTargetElement();
		const Rml::Element* root = m_root.get();
		const std::optional<int> index = numberOf(target, "index", root);
		const std::optional<int> pitch = numberOf(target, "pitch", root);
		if (!m_pattern.is_object() || !index || waiting())
			return;
		m_changed = false;
		m_edited.clear();
		m_gesture = Gesture::None;
		m_pressPitch = -1;
		m_pressIndex = -1;
		m_pressShift = false;
		m_dragged = false;
		m_dragPitchDelta = 0;
		m_dragIndexDelta = 0;
		const HeldModifiers keys = heldModifiers(event);
		const bool alt = keys.alt;
		if (within(target, "pattern-bars", root))
		{
			m_gesture = Gesture::Values;
			drag(event);
		}
		else if (m_stepInput && pitch && within(target, "pattern-step", root))
		{
			// Step input: a click in the steps moves the step input cursor (p. 920).
			moveStepInputCursor(*index);
			return;
		}
		else if (pitch && within(target, "pattern-step", root))
		{
			const auto mouseX = event.GetParameter<float>("mouse_x", 0.0F);
			const bool tieTool = (m_tool == "draw" || alt) && !m_stepInput;
			if (tieTool)
			{
				const std::pair<int, int> handle = tieHandleAt(target, mouseX);
				if (handle.first >= 0)
				{
					// A press at a step's end drags its tie (pp. 927-928).
					m_lane = handle.first;
					m_pressPitch = handle.first;
					m_pressIndex = handle.second;
					m_gesture = Gesture::Tie;
					m_gestureLanes = m_pattern.at("lanes");
				}
				else if (const std::optional<int> boundary = tieBoundaryAt(target, mouseX); boundary.has_value())
				{
					// A click on a tie's grid line cuts it with the scissors pointer; with Alt the step selection tool
					// cuts the ties of the selected steps at the line, or the one clicked (p. 928).
					m_lane = *pitch;
					cutTiesAt(*pitch, *boundary, m_tool == "select");
					return;
				}
			}
			if (m_gesture == Gesture::None)
			{
				m_lane = *pitch;
				const Json* pressed = step(*pitch, *index, true);
				if (tieTool)
				{
					// The draw tool adds a step, or removes the one clicked, and its drag to the right more (p. 923).
					m_gesture = pressed != nullptr ? Gesture::Remove : Gesture::Add;
					if (pressed != nullptr)
						removeStep(*pitch, pressed->at("index").get<int>());
					else
						addStep(*pitch, *index);
				}
				else
				{
					// The step selection tool selects (p. 925): with Shift more, with Ctrl (Cmd) one on or off; pressed
					// on a step it drags the selected steps, copying them while Alt is held during the drag (p. 926).
					const bool shift = keys.shift;
					const bool ctrl = keys.ctrl;
					const std::pair<int, int> cell{*pitch, pressed != nullptr ? pressed->at("index").get<int>() : -1};
					if (pressed == nullptr)
					{
						if (!shift && !ctrl)
							m_selection.clear();
					}
					else if (ctrl && m_selection.count(cell) != 0)
					{
						m_selection.erase(cell);
					}
					else
					{
						if (!shift && !ctrl && m_selection.count(cell) == 0)
						{
							m_selection.clear();
							m_selection.insert(cell);
						}
						else if (shift || ctrl)
						{
							m_selection.insert(cell);
						}
						if (!ctrl)
						{
							m_pressPitch = *pitch;
							m_pressIndex = *index;
							m_pressShift = shift;
							m_pressSelection = m_selection;
							m_gestureLanes = m_pattern.at("lanes");
							m_gestureCopy = false;
							m_gesture = Gesture::Move;
						}
					}
				}
			}
		}
		if (m_gesture != Gesture::None)
			listen(true);
		refresh();
	}

	void PatternEditor::drag(Rml::Event& event)
	{
		if (m_gesture == Gesture::None)
			return;
		if (m_gesture == Gesture::Move)
		{
			dragMove(event);
			return;
		}
		if (m_gesture == Gesture::Tie)
		{
			dragTie(event);
			return;
		}
		Rml::Element* target = event.GetTargetElement();
		const Rml::Element* root = m_root.get();
		const std::optional<int> index = numberOf(target, "index", root);
		if (!index)
			return;
		if (m_gesture == Gesture::Values)
		{
			Rml::Element* cell = target;
			while (cell != nullptr && !cell->IsClassSet("pattern-bar-cell"))
				cell = cell->GetParentNode();
			if (cell == nullptr)
				return;
			const float top = cell->GetAbsoluteOffset(Rml::BoxArea::Border).y;
			const float height = std::max(cell->GetBox().GetSize(Rml::BoxArea::Border).y, 1.0F);
			const auto y = event.GetParameter<float>("mouse_y", top);
			setValue(*index, 1.0 - ((y - top) / height));
			refresh();
			return;
		}
		if (numberOf(target, "pitch", root).value_or(-1) != m_lane || !within(target, "pattern-step", root))
			return;
		const bool changed = m_changed;
		if (m_gesture == Gesture::Add)
			addStep(m_lane, *index);
		else if (const Json* pressed = step(m_lane, *index); pressed != nullptr)
			removeStep(m_lane, *index);
		if (m_changed != changed || m_changed)
			refresh();
	}

	void PatternEditor::dragMove(Rml::Event& event)
	{
		Rml::Element* target = event.GetTargetElement();
		const Rml::Element* root = m_root.get();
		const std::optional<int> index = numberOf(target, "index", root);
		const std::optional<int> pitch = numberOf(target, "pitch", root);
		if (!index || !pitch)
			return;
		m_dragged = true;
		if (m_pattern.at("mode") == "drum")
		{
			// Drum lanes follow the rows' order: dragging one row down is the next lane (pp. 921, 926).
			const int from = rowOf(m_pressPitch);
			const int to = rowOf(*pitch);
			if (from < 0 || to < 0)
				return;
			m_dragPitchDelta = to - from;
		}
		else
		{
			m_dragPitchDelta = *pitch - m_pressPitch;
		}
		m_dragIndexDelta = *index - m_pressIndex;
		moveSelected(heldModifiers(event).alt, m_dragPitchDelta, m_dragIndexDelta);
		refresh();
	}

	void PatternEditor::dragTie(Rml::Event& event)
	{
		if (m_pressPitch < 0 || m_pressIndex < 0)
			return;
		m_dragged = true;
		m_pattern["lanes"] = m_gestureLanes;
		m_edited.clear();
		Json* found = lane(m_pressPitch);
		if (found == nullptr)
			return;
		const int laneLen = std::max(laneLength(m_pressPitch), 1);
		const int start = m_pressIndex;
		// The span is how many cells the mouse is from the step's start: left of the start is one cell, and past the
		// pattern's end the tie wraps around it (pp. 927-928).
		int span = 1;
		Rml::Element* laneSteps = m_root.get() != nullptr
			? m_root.get()->QuerySelector(
				  ".pattern-lane[pitch=\"" + std::to_string(m_pressPitch) + "\"] .pattern-lane-steps")
			: nullptr;
		if (laneSteps != nullptr)
		{
			const float left = laneSteps->GetAbsoluteOffset(Rml::BoxArea::Border).x;
			const float width = std::max(laneSteps->GetBox().GetSize(Rml::BoxArea::Border).x, 1.0F);
			const float cells =
				(event.GetParameter<float>("mouse_x", 0.0F) - left) * static_cast<float>(laneLen) / width;
			if (cells >= static_cast<float>(start))
				span = std::clamp(static_cast<int>(std::floor(cells)) - start + 1, 1, laneLen);
		}
		bool have = false;
		Json dragged = Json::object();
		for (const Json& one : found->at("steps"))
			if (one.at("index") == start)
			{
				dragged = one;
				have = true;
				break;
			}
		if (!have)
			return;
		dragged["length"] = span;
		Json steps = Json::array();
		for (const Json& one : found->at("steps"))
		{
			const int at = one.at("index").get<int>();
			if (at == start)
				continue;
			if (wrapIndex(at - start, laneLen) < span)
				continue; // tied into the dragged step (p. 927)
			steps.push_back(one);
		}
		steps.push_back(dragged);
		std::sort(steps.begin(), steps.end(),
			[](const Json& a, const Json& b) { return a.at("index").get<int>() < b.at("index").get<int>(); });
		found->at("steps") = std::move(steps);
		if (m_pattern.at("mode") == "mono")
		{
			// In mono mode no other lane may hold the cells the tie covers.
			for (Json& each : m_pattern.at("lanes"))
			{
				if (each.at("pitch") == m_pressPitch)
					continue;
				Json kept = Json::array();
				for (const Json& one : each.at("steps"))
				{
					const int at = one.at("index").get<int>();
					const int otherSpan = one.value("length", 1);
					bool overlaps = false;
					for (int cell = 0; cell < otherSpan && !overlaps; ++cell)
						overlaps = wrapIndex(at + cell - start, laneLen) < span;
					if (!overlaps)
						kept.push_back(one);
				}
				each["steps"] = std::move(kept);
			}
		}
		m_edited.insert(m_pressPitch);
		m_changed = m_pattern.at("lanes") != m_gestureLanes;
		refresh();
	}

	void PatternEditor::moveSelected(bool copy, int pitchDelta, int indexDelta)
	{
		m_pattern["lanes"] = m_gestureLanes;
		m_edited.clear();
		const bool mono = m_pattern.at("mode") == "mono";
		if (copy && mono)
			pitchDelta = 0; // mono plays one step at a time, so a copy goes on the lane it is on (p. 926)
		if (pitchDelta == 0 && indexDelta == 0)
		{
			m_selection = m_pressSelection;
			m_changed = false;
			return;
		}
		const bool drum = m_pattern.at("mode") == "drum";
		struct Moving
		{
			int fromPitch;
			int fromIndex;
			int toPitch;
			int toIndex;
			Json step;
		};
		std::vector<Moving> moving;
		for (const auto& [pitch, index] : m_pressSelection)
		{
			const Json* from = step(pitch, index);
			if (from == nullptr)
				continue;
			int toPitch = pitch + pitchDelta;
			if (drum)
			{
				// Drum mode moves the steps by rows, leaving out those that would end beyond the last row.
				const std::vector<int> pitches = rows();
				const int fromRow = rowOf(pitch);
				const int row = fromRow + pitchDelta;
				if (fromRow < 0 || row < 0 || row >= static_cast<int>(pitches.size()))
					continue;
				toPitch = pitches.at(static_cast<size_t>(row));
			}
			if (toPitch < 0 || toPitch > 127)
				continue;
			const int length = laneLength(toPitch);
			if (length <= 0)
				continue;
			Json moved = *from;
			const int toIndex = wrapIndex(index + indexDelta, length);
			moved["index"] = toIndex;
			moving.push_back({pitch, index, toPitch, toIndex, std::move(moved)});
		}
		if (moving.empty())
		{
			m_selection = m_pressSelection;
			m_changed = false;
			return;
		}
		// The steps that move leave their places unless the drag copies them.
		if (!copy)
			for (const Moving& each : moving)
				if (Json* source = lane(each.fromPitch))
				{
					Json& steps = source->at("steps");
					const auto erased = std::remove_if(steps.begin(), steps.end(),
						[&each](const Json& one) { return one.at("index") == each.fromIndex; });
					if (erased != steps.end())
						m_edited.insert(each.fromPitch);
					steps.erase(erased, steps.end());
				}
		std::set<std::pair<int, int>> selection;
		for (const Moving& each : moving)
			if (const std::optional<int> placed = placeStep(each.toPitch, each.toIndex, each.step, true))
				selection.emplace(each.toPitch, *placed);
		m_selection = std::move(selection);
		m_gestureCopy = copy;
		m_changed = true;
	}

	void PatternEditor::release()
	{
		listen(false);
		Gesture gesture = m_gesture;
		m_gesture = Gesture::None;
		if (gesture == Gesture::Tie && !m_dragged && m_pressPitch >= 0 && m_pressIndex >= 0)
		{
			// A click on a step's end without a drag removes the step, as elsewhere on it (p. 923).
			if (const Json* pressed = step(m_pressPitch, m_pressIndex, true); pressed != nullptr)
			{
				removeStep(m_pressPitch, pressed->at("index").get<int>());
				m_changed = true;
				gesture = Gesture::None; // Edit steps
				refresh();
			}
		}
		else if (gesture == Gesture::Move && !m_changed && !m_pressShift && m_pressPitch >= 0 && m_pressIndex >= 0)
		{
			// A plain click on one of several selected steps selects only that one (p. 925).
			if (const Json* pressed = step(m_pressPitch, m_pressIndex, true); pressed != nullptr)
				m_selection = {{m_pressPitch, pressed->at("index").get<int>()}};
			refresh();
		}
		// What the gesture changed goes to the engine, whose answer shows the project; else the project that came
		// while it went on shows now.
		if (m_changed)
		{
			if (m_stale)
				takeOtherLanes();
			std::string description = "Edit steps";
			if (gesture == Gesture::Values)
				description = "Change step parameters";
			else if (gesture == Gesture::Move)
				description = m_gestureCopy ? "Copy steps" : "Move steps";
			else if (gesture == Gesture::Tie)
				description = "Tie steps";
			sendLanes(description);
		}
		else if (m_stale)
		{
			load();
		}
		m_changed = false;
		m_stale = false;
		m_edited.clear();
		m_gestureCopy = false;
		m_pressPitch = -1;
		m_pressIndex = -1;
	}

	std::pair<int, int> PatternEditor::tieHandleAt(Rml::Element* target, float mouseX) const
	{
		const Rml::Element* root = m_root.get();
		if (target == nullptr || root == nullptr || !within(target, "pattern-step", root))
			return {-1, -1};
		const std::optional<int> pitch = numberOf(target, "pitch", root);
		const std::optional<int> index = numberOf(target, "index", root);
		if (!pitch || !index)
			return {-1, -1};
		const Json* covering = step(*pitch, *index, true);
		if (covering == nullptr)
			return {-1, -1};
		const int start = covering->at("index").get<int>();
		const int laneLen = std::max(laneLength(*pitch), 1);
		if (*index != wrapIndex(start + covering->value("length", 1) - 1, laneLen))
			return {-1, -1};
		const float ratio =
			root->GetContext() != nullptr ? root->GetContext()->GetDensityIndependentPixelRatio() : 1.0F;
		const float origin = target->GetAbsoluteOffset(Rml::BoxArea::Border).x;
		const float width = target->GetBox().GetSize(Rml::BoxArea::Border).x;
		const float edge = std::max(width * 0.25F, 6.0F * ratio);
		if (width > 2.0F * edge && mouseX - origin < width - edge)
			return {-1, -1};
		return {*pitch, start};
	}

	std::optional<int> PatternEditor::tieBoundaryAt(Rml::Element* target, float mouseX) const
	{
		const Rml::Element* root = m_root.get();
		if (target == nullptr || root == nullptr || !within(target, "pattern-step", root))
			return std::nullopt;
		const std::optional<int> pitch = numberOf(target, "pitch", root);
		const std::optional<int> index = numberOf(target, "index", root);
		if (!pitch || !index)
			return std::nullopt;
		const Json* covering = step(*pitch, *index, true);
		if (covering == nullptr || covering->at("index") == *index)
			return std::nullopt;
		const float ratio =
			root->GetContext() != nullptr ? root->GetContext()->GetDensityIndependentPixelRatio() : 1.0F;
		const float origin = target->GetAbsoluteOffset(Rml::BoxArea::Border).x;
		const float width = target->GetBox().GetSize(Rml::BoxArea::Border).x;
		const float edge = std::max(width * 0.25F, 6.0F * ratio);
		if (mouseX - origin > edge)
			return std::nullopt;
		return index;
	}

	void PatternEditor::cutTiesAt(int pitch, int boundary, bool selectionOnly)
	{
		if (!m_pattern.is_object() || waiting())
			return;
		// The step clicked: the one whose tie covers the grid line (p. 928). With the step selection tool, the selected
		// steps' ties are cut when the clicked one is among them; otherwise only the clicked one is.
		const Json* clicked = step(pitch, boundary, true);
		if (clicked == nullptr)
			return;
		const std::pair<int, int> clickedStep{pitch, clicked->at("index").get<int>()};
		std::set<std::pair<int, int>> targets;
		if (selectionOnly && m_selection.count(clickedStep) != 0)
			targets = m_selection;
		else
			targets.insert(clickedStep);
		bool changed = false;
		for (const auto& [onPitch, startIndex] : targets)
		{
			Json* found = lane(onPitch);
			if (found == nullptr)
				continue;
			const int laneLen = std::max(laneLength(onPitch), 1);
			Json& steps = found->at("steps");
			for (size_t i = 0; i < steps.size(); ++i)
			{
				if (steps.at(i).at("index") != startIndex)
					continue;
				const Json one = steps.at(i);
				const int span = one.value("length", 1);
				const int into = wrapIndex(boundary - startIndex, laneLen);
				if (into <= 0 || into >= span)
					break;
				Json first = one;
				first["length"] = into;
				Json second = one;
				second["index"] = wrapIndex(startIndex + into, laneLen);
				second["length"] = span - into;
				steps.at(i) = std::move(first);
				steps.push_back(std::move(second));
				std::sort(steps.begin(), steps.end(),
					[](const Json& a, const Json& b) { return a.at("index").get<int>() < b.at("index").get<int>(); });
				m_edited.insert(onPitch);
				changed = true;
				break;
			}
		}
		if (!changed)
			return;
		m_changed = false;
		m_gesture = Gesture::None;
		sendLanes("Cut ties");
		refresh();
	}

	std::pair<int, int> PatternEditor::pasteAnchor() const
	{
		if (!m_selection.empty())
			return *m_selection.begin();
		return {m_lane >= 0 ? m_lane : 60, 0};
	}

	void PatternEditor::copySelection(bool cut)
	{
		if (!m_pattern.is_object() || m_selection.empty() || waiting())
			return;
		int anchorPitch = 128;
		int anchorIndex = 1000000;
		for (const auto& [pitch, index] : m_selection)
			if (step(pitch, index) != nullptr)
			{
				anchorPitch = std::min(anchorPitch, pitch);
				anchorIndex = std::min(anchorIndex, index);
			}
		if (anchorPitch > 127)
			return;
		m_clipboard.clear();
		for (const auto& [pitch, index] : m_selection)
		{
			const Json* found = step(pitch, index);
			if (found == nullptr)
				continue;
			CopiedStep copied;
			copied.pitch = pitch;
			copied.indexOffset = index - anchorIndex;
			copied.step = *found;
			m_clipboard.push_back(std::move(copied));
		}
		m_clipboardPitch = anchorPitch;
		if (cut)
		{
			for (const auto& [pitch, index] : std::set<std::pair<int, int>>(m_selection))
				removeStep(pitch, index);
			m_changed = false;
			sendLanes("Cut steps");
		}
		refresh();
	}

	void PatternEditor::pasteSteps(int pitch, int index)
	{
		if (!m_pattern.is_object() || m_clipboard.empty() || waiting())
			return;
		const bool drum = m_pattern.at("mode") == "drum";
		const int pasteRow = drum ? rowOf(pitch) : -1;
		const int anchorRow = drum ? rowOf(m_clipboardPitch) : -1;
		if (drum && (pasteRow < 0 || anchorRow < 0))
			return;
		struct Placing
		{
			int pitch;
			int index;
			Json step;
		};
		std::vector<Placing> placing;
		for (const CopiedStep& each : m_clipboard)
		{
			int toPitch = pitch + (each.pitch - m_clipboardPitch);
			if (drum)
			{
				// Drum mode places the steps by rows, leaving out those beyond the last row.
				const std::vector<int> pitches = rows();
				const int fromRow = rowOf(each.pitch);
				const int row = pasteRow + (fromRow - anchorRow);
				if (fromRow < 0 || row < 0 || row >= static_cast<int>(pitches.size()))
					continue;
				toPitch = pitches.at(static_cast<size_t>(row));
			}
			if (toPitch < 0 || toPitch > 127)
				continue;
			Json moved = each.step;
			moved["index"] = index + each.indexOffset;
			placing.push_back({toPitch, index + each.indexOffset, std::move(moved)});
		}
		if (placing.empty())
			return;
		std::set<std::pair<int, int>> placed;
		for (const Placing& each : placing)
			if (const std::optional<int> at = placeStep(each.pitch, each.index, each.step, true))
				placed.emplace(each.pitch, *at);
		if (placed.empty())
			return;
		m_selection = std::move(placed);
		m_changed = false;
		sendLanes("Paste steps");
		refresh();
	}

	void PatternEditor::duplicateSelection()
	{
		if (!m_pattern.is_object() || m_selection.empty() || waiting())
			return;
		int first = 1000000;
		int last = -1;
		for (const auto& [pitch, index] : m_selection)
		{
			const Json* found = step(pitch, index);
			if (found == nullptr)
				continue;
			first = std::min(first, index);
			last = std::max(last, index + found->value("length", 1) - 1);
		}
		// The copies go after the span the selected steps cover, the last step's ties included.
		const int span = std::max(last - first + 1, 1);
		struct Copy
		{
			int pitch;
			int index;
			Json step;
		};
		std::vector<Copy> copies;
		for (const auto& [pitch, index] : m_selection)
		{
			const Json* found = step(pitch, index);
			if (found == nullptr)
				continue;
			copies.push_back({pitch, index + span, *found});
		}
		if (copies.empty())
			return;
		std::set<std::pair<int, int>> placed;
		for (const Copy& each : copies)
			if (const std::optional<int> at = placeStep(each.pitch, each.index, each.step, true))
				placed.emplace(each.pitch, *at);
		if (placed.empty())
			return;
		m_selection = std::move(placed);
		m_changed = false;
		sendLanes("Duplicate steps");
		refresh();
	}

	void PatternEditor::applyLegato(bool remove)
	{
		if (!m_pattern.is_object() || waiting())
			return;
		const bool chosen = !m_selection.empty();
		const std::set<std::pair<int, int>> selection = m_selection;
		const bool mono = m_pattern.at("mode") == "mono";
		// A lane that follows the pattern's length and resolution: in mono mode every lane, in poly mode those
		// without a length or resolution of their own. Their steps extend to the next start on any such lane, as
		// the pattern plays them (p. 903); the others to the next step of their lane.
		const auto followsPattern = [](const Json& each)
		{ return each.value("length", 0) <= 0 && (!each.contains("resolution") || each.at("resolution").is_null()); };
		std::set<int> patternStarts;
		if (mono)
		{
			for (const Json& each : m_pattern.at("lanes"))
				for (const Json& one : each.at("steps"))
					patternStarts.insert(one.at("index").get<int>());
		}
		else
		{
			for (const Json& each : m_pattern.at("lanes"))
				if (followsPattern(each))
					for (const Json& one : each.at("steps"))
						patternStarts.insert(one.at("index").get<int>());
		}
		bool changed = false;
		for (Json& each : m_pattern.at("lanes"))
		{
			const int pitch = each.at("pitch").get<int>();
			const int length = std::max(laneLength(pitch), 1);
			const bool across = mono || followsPattern(each);
			Json& steps = each.at("steps");
			for (size_t i = 0; i < steps.size(); ++i)
			{
				Json& step = steps.at(i);
				if (chosen && selection.count({pitch, step.at("index").get<int>()}) == 0)
					continue;
				const int oldLength = step.value("length", 1);
				int newLength = 1;
				if (!remove)
				{
					const int start = step.at("index").get<int>();
					int distance = length;
					const auto nearer = [&](int at)
					{
						const int d = wrapIndex(at - start, length);
						if (d > 0 && d < distance)
							distance = d;
					};
					if (across)
					{
						for (const int at : patternStarts)
							nearer(at);
					}
					else
					{
						for (const Json& other : steps)
							if (other.at("index") != start)
								nearer(other.at("index").get<int>());
					}
					newLength = distance >= length ? oldLength : distance;
				}
				if (newLength != oldLength)
				{
					step["length"] = newLength;
					changed = true;
				}
			}
		}
		if (!changed)
			return;
		for (Json& each : m_pattern.at("lanes"))
			m_edited.insert(each.at("pitch").get<int>());
		m_changed = false;
		sendLanes(remove ? "Remove legato" : "Apply legato");
		refresh();
	}

	void PatternEditor::copyStepsToLane(int fromPitch, int toPitch)
	{
		if (!m_pattern.is_object() || waiting() || fromPitch == toPitch || lane(fromPitch) == nullptr)
			return;
		const bool chosen = !m_selection.empty();
		std::vector<Json> copied;
		for (const Json& one : lane(fromPitch)->at("steps"))
			if (!chosen || m_selection.count({fromPitch, one.at("index").get<int>()}) != 0)
				copied.push_back(one);
		if (copied.empty())
			return;
		// The steps that fit the other lane's length go; the others are left out (p. 904).
		bool placed = false;
		for (const Json& one : copied)
			if (placeStep(toPitch, one.at("index").get<int>(), one, false).has_value())
				placed = true;
		if (!placed)
			return;
		m_changed = false;
		sendLanes("Copy steps to lane");
		refresh();
	}

	void PatternEditor::doubleLaneResolution(int pitch)
	{
		if (!m_pattern.is_object() || waiting() || m_pattern.at("mode") == "mono")
			return;
		Json* found = lane(pitch);
		if (found == nullptr)
			return;
		const bool ownResolution = found->contains("resolution") && !found->at("resolution").is_null();
		const std::string text =
			ownResolution ? found->at("resolution").get<std::string>() : m_pattern.at("resolution").get<std::string>();
		std::optional<engine::midi::NoteValue> value = engine::midi::noteValueFromString(text);
		const int length = laneLength(pitch);
		if (!value || value->denominator >= 64 || length * 2 > 128)
			return;
		value->denominator *= 2;
		(*found)["resolution"] = engine::midi::toString(*value);
		(*found)["length"] = length * 2;
		Json& steps = found->at("steps");
		for (Json& each : steps)
		{
			each["index"] = each.at("index").get<int>() * 2;
			each["length"] = each.value("length", 1) * 2;
		}
		std::set<std::pair<int, int>> selection;
		for (const auto& [onPitch, onIndex] : m_selection)
			selection.emplace(onPitch, onPitch == pitch ? onIndex * 2 : onIndex);
		m_selection = std::move(selection);
		m_edited.insert(pitch);
		m_changed = false;
		sendLanes("Double step resolution of step lane");
		refresh();
	}

	void PatternEditor::clearLane(int pitch)
	{
		if (!m_pattern.is_object() || waiting() || lane(pitch) == nullptr)
			return;
		lane(pitch)->at("steps") = Json::array();
		for (auto it = m_selection.begin(); it != m_selection.end();)
			it = it->first == pitch ? m_selection.erase(it) : std::next(it);
		m_edited.insert(pitch);
		m_changed = false;
		sendLanes("Remove all steps from step lane");
		refresh();
	}

	void PatternEditor::clearPattern()
	{
		if (!m_pattern.is_object() || waiting())
			return;
		for (Json& each : m_pattern.at("lanes"))
		{
			each.at("steps") = Json::array();
			m_edited.insert(each.at("pitch").get<int>());
		}
		m_selection.clear();
		m_changed = false;
		sendLanes("Remove all steps from pattern");
		refresh();
	}

	void PatternEditor::sortLanes()
	{
		if (!m_pattern.is_object() || waiting())
			return;
		std::stable_sort(m_pattern.at("lanes").begin(), m_pattern.at("lanes").end(),
			[](const Json& a, const Json& b) { return a.at("pitch").get<int>() < b.at("pitch").get<int>(); });
		m_changed = false;
		sendLanes("Sort lanes by pitch");
	}

	void PatternEditor::startRename(int pitch)
	{
		Rml::Element* root = m_root.get();
		if (root == nullptr || lane(pitch) == nullptr)
			return;
		finishRename(true);
		m_renaming = pitch;
		m_lane = pitch;
		Rml::Element* element = root->QuerySelector(".pattern-lane[pitch=\"" + std::to_string(pitch) + "\"]");
		Rml::Element* field = element != nullptr ? element->QuerySelector(".pattern-lane-name-field") : nullptr;
		if (element == nullptr || field == nullptr)
		{
			m_renaming = -1;
			return;
		}
		const Json* found = lane(pitch);
		const std::string name = found != nullptr && !found->value("name", std::string()).empty()
			? found->at("name").get<std::string>()
			: engine::midi::pitchName(pitch);
		m_renameInitial = name;
		element->SetClass("renaming", true);
		field->SetAttribute("value", name);
		field->Focus();
		if (auto* input = dynamic_cast<Rml::ElementFormControlInput*>(field))
			input->Select();
		if (Rml::Context* context = field->GetContext())
			context->RequestNextUpdate(0);
	}

	void PatternEditor::finishRename(bool keep)
	{
		if (m_renaming < 0)
			return;
		const int pitch = std::exchange(m_renaming, -1);
		Rml::Element* root = m_root.get();
		if (root == nullptr)
			return;
		Rml::Element* element = root->QuerySelector(".pattern-lane[pitch=\"" + std::to_string(pitch) + "\"]");
		if (element != nullptr)
			element->SetClass("renaming", false);
		const Rml::Element* field = element != nullptr ? element->QuerySelector(".pattern-lane-name-field") : nullptr;
		if (!keep || field == nullptr || !m_pattern.is_object())
			return;
		const auto typed = field->GetAttribute<Rml::String>("value", "");
		Json* found = lane(pitch);
		if (found == nullptr)
			return;
		const std::string before = found->value("name", std::string());
		// A lane without a name keeps it empty when the field goes away without another name typed: it opened with
		// the pitch name, which is only shown, not saved.
		if (typed == before || (before.empty() && (typed.empty() || typed == m_renameInitial)))
			return;
		(*found)["name"] = typed;
		m_edited.insert(pitch);
		m_changed = false;
		sendLanes("Rename step lane");
		refresh();
	}

	void PatternEditor::randomizeParameter()
	{
		if (!m_pattern.is_object() || waiting())
			return;
		const size_t index = parameterIndexOf(m_parameter);
		Json parameters = {{"pattern", m_pattern.at("id")}, {"parameter", m_parameter},
			{"minimum", m_randomize.at(index).first}, {"maximum", m_randomize.at(index).second}};
		if (!m_selection.empty())
		{
			parameters["selection"] = Json::array();
			for (const auto& [pitch, stepIndex] : m_selection)
				parameters["selection"].push_back({{"pitch", pitch}, {"index", stepIndex}});
		}
		else
		{
			if (lane(m_lane) == nullptr)
				return;
			parameters["lane"] = m_lane;
		}
		const Json sent = {{"pattern", m_pattern.at("id")}};
		m_sent = sent;
		m_answered = 0;
		m_binding.send("pattern.randomizeParameter", std::move(parameters),
			[this, alive = std::weak_ptr<bool>(m_alive), sent](const engine::Result& result)
			{
				if (alive.expired() || m_sent != sent)
					return;
				m_answered = m_binding.handed();
				m_sent = nullptr;
				if (result.ok())
				{
					m_sent = result.value.at("pattern");
					m_sent["pattern"] = m_sent.at("id");
					m_sent.erase("id");
					if (result.value.contains("selection"))
					{
						m_selection.clear();
						for (const Json& each : result.value.at("selection"))
							m_selection.emplace(each.at("pitch").get<int>(), each.at("index").get<int>());
					}
				}
				if (m_gesture == Gesture::None)
					load();
				flushEuclidean();
			});
		refresh();
	}

	void PatternEditor::updateRandomize(Rml::Element& root) const
	{
		const Parameter& parameter = parameterOf(m_parameter);
		const size_t index = parameterIndexOf(m_parameter);
		const int decimals = parameter.whole ? 0 : 2;
		const float step = parameter.whole ? 1.0F : 0.01F;
		for (const auto& [key, value] :
			{std::pair{"minimum", m_randomize.at(index).first}, std::pair{"maximum", m_randomize.at(index).second}})
		{
			Rml::Element* field = root.QuerySelector(std::string("valuefield[pattern-randomize=") + key + "]");
			if (field == nullptr)
				continue;
			field->SetAttribute("min", widgets::format(static_cast<float>(parameter.low), decimals));
			field->SetAttribute("max", widgets::format(static_cast<float>(parameter.high), decimals));
			field->SetAttribute("step", widgets::format(step, 2));
			field->SetAttribute("decimals", std::to_string(decimals));
			field->SetAttribute("value", widgets::format(static_cast<float>(value), decimals));
			field->SetAttribute("title",
				m_strings.text(key == std::string("minimum") ? "pattern.randomizeMin" : "pattern.randomizeMax"));
		}
	}

	void PatternEditor::showStepInputCursor()
	{
		Rml::Element* root = m_root.get();
		if (root == nullptr)
			return;
		Rml::ElementList cells;
		root->GetElementsByClassName(cells, "pattern-step");
		for (Rml::Element* cell : cells)
		{
			const int index = std::stoi(attribute(*cell, "index"));
			cell->SetClass("step-input", m_stepInput && index == m_stepPosition);
		}
	}

	void PatternEditor::moveStepInputCursor(int index)
	{
		if (!m_pattern.is_object() || waiting())
			return;
		const int length = std::max(m_pattern.at("length").get<int>(), 1);
		m_stepPosition = wrapIndex(index, length);
		m_binding.send("editor.set", {{"editor", m_name}, {"stepPosition", m_stepPosition}});
		showStepInputCursor();
	}

	void PatternEditor::stepInputClear(int index)
	{
		if (!m_pattern.is_object() || waiting())
			return;
		bool changed = false;
		for (Json& each : m_pattern.at("lanes"))
		{
			const int pitch = each.at("pitch").get<int>();
			Json& steps = each.at("steps");
			const size_t before = steps.size();
			steps.erase(std::remove_if(
							steps.begin(), steps.end(), [index](const Json& one) { return one.at("index") == index; }),
				steps.end());
			if (steps.size() != before)
			{
				changed = true;
				m_edited.insert(pitch);
				m_selection.erase({pitch, index});
			}
		}
		if (!changed)
			return;
		m_changed = false;
		sendLanes("Delete steps");
		refresh();
	}

	void PatternEditor::listen(bool document)
	{
		if (Rml::Element* listened = m_document.get())
			listened->RemoveEventListener(Rml::EventId::Mouseup, this);
		m_document.reset();
		if (const Rml::Element* root = m_root.get(); document && root != nullptr)
			if (Rml::ElementDocument* owner = root->GetOwnerDocument())
			{
				owner->AddEventListener(Rml::EventId::Mouseup, this);
				m_document = owner->GetObserverPtr();
			}
	}

	void PatternEditor::click(Rml::Element& target)
	{
		const std::string id = target.GetId();
		const std::optional<int> pitch = numberOf(&target, "pitch", m_root.get());
		if (id == "pattern-new-drum" || id == "pattern-new-melodic")
		{
			m_binding.send("pattern.add", {{"part", m_part}, {"mode", id == "pattern-new-drum" ? "drum" : "poly"}});
			return;
		}
		if (!m_pattern.is_object())
			return;
		if (id == "pattern-inspector-toggle")
		{
			m_inspector = !m_inspector;
			if (Rml::Element* root = m_root.get())
				if (Rml::Element* inspector = root->QuerySelector(".pattern-inspector"))
					inspector->SetClass("hidden", !m_inspector);
			target.SetClass("checked", m_inspector);
			return;
		}
		if (target.IsClassSet("section-header") && within(&target, "pattern-inspector", m_root.get()))
		{
			Rml::Element* section = target.GetParentNode();
			if (section != nullptr)
			{
				section->SetClass("collapsed", !section->IsClassSet("collapsed"));
				const std::string name = attribute(*section, "section");
				if (section->IsClassSet("collapsed"))
					m_collapsed.insert(name);
				else
					m_collapsed.erase(name);
			}
			return;
		}
		if (target.HasAttribute("pattern-mode"))
		{
			set({{"mode", attribute(target, "pattern-mode")}});
		}
		else if (target.HasAttribute("pattern-tool"))
		{
			m_tool = attribute(target, "pattern-tool");
			refresh();
		}
		else if (target.HasAttribute("parameter"))
		{
			m_parameter = attribute(target, "parameter");
			refresh();
		}
		else if (pitch && target.IsClassSet("pattern-lane-name"))
		{
			m_lane = *pitch;
			refresh();
		}
		else if (id == "pattern-step-input")
		{
			m_binding.send("editor.set", {{"editor", m_name}, {"stepInput", !m_stepInput}});
		}
		else if (waiting())
		{
			// Until a mode switch's or a shorter Number of Steps' answer brings the lanes, nothing edits them: the
			// copy would show, and send, what the engine won't have (#1532).
		}
		else if (id == "pattern-randomize-parameter")
		{
			randomizeParameter();
		}
		else if (target.HasAttribute("pattern-edit"))
		{
			const std::string edit = attribute(target, "pattern-edit");
			if (edit == "tie")
				tie(false);
			else if (edit == "split")
				tie(true);
			else if (edit == "legato")
				applyLegato(false);
			else if (edit == "removeLegato")
				applyLegato(true);
			else if (edit == "doubleResolution")
				doubleLength(true);
			else if (edit == "doubleLength")
				doubleLength(false);
		}
		else if (target.HasAttribute("pattern-generator"))
		{
			generate(target);
		}
		else if (pitch && (target.IsClassSet("pattern-lane-mute") || target.IsClassSet("pattern-lane-solo")))
		{
			if (Json* found = lane(*pitch))
			{
				const char* key = target.IsClassSet("pattern-lane-mute") ? "mute" : "solo";
				(*found)[key] = !found->value(key, false);
				sendLanes(std::string(key == std::string("mute") ? "Mute" : "Solo") + " step lane");
				refresh();
			}
		}
		else if (id == "pattern-add-lane")
		{
			// The next pitch without a lane, from Bass Drum 1 up.
			int free = 36;
			while (free < 127 && lane(free) != nullptr)
				++free;
			if (lane(free) == nullptr)
			{
				m_pattern.at("lanes").push_back({{"pitch", free}, {"steps", Json::array()}});
				m_lane = free;
				sendLanes("Add step lane");
			}
		}
		else if (id == "pattern-remove-lane" && lane(m_lane) != nullptr)
		{
			Json& lanes = m_pattern.at("lanes");
			lanes.erase(std::remove_if(lanes.begin(), lanes.end(),
							[this](const Json& each) { return each.at("pitch") == m_lane; }),
				lanes.end());
			sendLanes("Remove step lane");
		}
		else if (id == "pattern-tie" || id == "pattern-split")
		{
			tie(id == "pattern-split");
		}
		else if (id == "pattern-double-length" || id == "pattern-double-resolution")
		{
			doubleLength(id == "pattern-double-resolution");
		}
	}

	void PatternEditor::change(Rml::Event& event)
	{
		Rml::Element* target = event.GetTargetElement();
		if (target == nullptr)
			return;
		if (m_renaming >= 0 && target->GetTagName() == "input")
		{
			// The field sends Change on every keystroke; Enter's linebreak keeps the name, as a text field elsewhere
			// does (ui/markers.cpp).
			if (event.GetParameter<bool>("linebreak", false))
				finishRename(true);
			return;
		}
		if (target->HasAttribute("pattern-randomize"))
		{
			const size_t index = parameterIndexOf(m_parameter);
			const Parameter& parameter = g_parameters.at(index);
			auto& range = m_randomize.at(index);
			const double value = std::clamp<double>(
				event.GetParameter<float>("value", static_cast<float>(range.first)), parameter.low, parameter.high);
			if (attribute(*target, "pattern-randomize") == "minimum")
				range.first = std::min(value, range.second);
			else
				range.second = std::max(value, range.first);
			refresh();
			return;
		}
		const std::string setting = attribute(*target, "pattern-setting");
		if (setting.empty())
			return;
		const int gesture = event.GetParameter<int>("gesture", 0);
		if (setting == "instrument")
		{
			if (const auto* list = rmlui_dynamic_cast<const Rml::ElementFormControlSelect*>(target))
			{
				const std::string chosen = Rml::String(list->GetValue());
				if (!chosen.empty())
					m_instrument = chosen;
			}
			return;
		}
		if (setting == "variation")
		{
			m_variation =
				std::clamp<double>(event.GetParameter<float>("value", static_cast<float>(m_variation)), 0.0, 1.0);
			return;
		}
		const int value = static_cast<int>(std::lround(event.GetParameter<float>("value", 0.0F)));
		const auto show = [target](int set)
		{
			if (attribute(*target, "value") != std::to_string(set))
				target->SetAttribute("value", std::to_string(set));
		};
		if (setting == "pulses")
		{
			const int set = std::clamp(value, 1, 128);
			if (set != m_euclideanPulses)
			{
				m_euclideanPulses = set;
				m_pendingPulses = set;
				m_pendingRotation = 0;
				m_pendingGesture = gesture;
				flushEuclidean();
			}
			show(set);
		}
		else if (setting == "rotation")
		{
			const int set = std::clamp(value, 0, 127);
			if (set != m_euclideanRotation)
			{
				const int delta = set - m_euclideanRotation;
				m_euclideanRotation = set;
				if (!m_pendingPulses.has_value())
					m_pendingRotation += delta;
				m_pendingGesture = gesture;
				flushEuclidean();
			}
			show(set);
		}
		else if (setting == "drumDensity")
		{
			m_drumDensity = std::clamp(value, 0, 100);
			show(m_drumDensity);
		}
		else if (setting == "shapeAmount")
		{
			m_shapeAmount = std::clamp(value, 1, 128);
			show(m_shapeAmount);
		}
		else if (setting == "shapeSpread")
		{
			m_shapeSpread = std::clamp(value, 0, 24);
			show(m_shapeSpread);
		}
		else if (setting == "ties")
		{
			m_ties = std::clamp(value, 0, 100);
			show(m_ties);
		}
		else if (setting == "tieMin")
		{
			m_tieMin = std::clamp(value, 1, 128);
			show(m_tieMin);
		}
		else if (setting == "tieMax")
		{
			m_tieMax = std::clamp(value, 1, 128);
			show(m_tieMax);
		}
		else if (setting == "repeats")
		{
			m_repeats = std::clamp(value, 0, 100);
			show(m_repeats);
		}
		else if (setting == "jumps")
		{
			m_jumps = std::clamp(value, 0, 24);
			show(m_jumps);
		}
		else if (setting == "densityAmount")
		{
			m_densityAmount = std::clamp(value, -100, 100);
			show(m_densityAmount);
		}
	}

	int PatternEditor::basePitch() const
	{
		return lane(m_lane) != nullptr ? m_lane : 60;
	}

	void PatternEditor::generate(Rml::Element& target)
	{
		if (!m_pattern.is_object() || waiting())
			return;
		const std::string kind = attribute(target, "pattern-generator");
		const std::string mode = m_pattern.at("mode").get<std::string>();
		const bool hasLane = lane(m_lane) != nullptr;
		const bool selection = !m_selection.empty();
		Json parameters = {{"generator", kind}};
		const auto addSelection = [&]()
		{
			if (!selection)
				return;
			parameters["selection"] = Json::array();
			for (const auto& [pitch, index] : m_selection)
				parameters["selection"].push_back({{"pitch", pitch}, {"index", index}});
		};
		if (kind == "every")
		{
			if (!hasLane)
				return;
			parameters["lane"] = m_lane;
			parameters["every"] = std::stoi(attribute(target, "every"));
		}
		else if (kind == "euclidean")
		{
			if (!hasLane)
				return;
			parameters["lane"] = m_lane;
			parameters["pulses"] = m_euclideanPulses;
			parameters["rotation"] = m_euclideanRotation;
		}
		else if (kind == "nudge")
		{
			if (mode != "mono")
			{
				if (!hasLane && !selection)
					return;
				if (!selection && hasLane)
					parameters["lane"] = m_lane;
			}
			parameters["direction"] = attribute(target, "direction");
			parameters["by"] = 1;
			addSelection();
		}
		else if (kind == "randomize")
		{
			if (mode == "drum")
			{
				if (!hasLane && !selection)
					return;
				if (!selection && hasLane)
					parameters["lane"] = m_lane;
				parameters["density"] = m_drumDensity / 100.0;
				parameters["instrument"] = m_instrument;
			}
			else
			{
				parameters["ties"] = m_ties / 100.0;
				parameters["tieMin"] = m_tieMin;
				parameters["tieMax"] = m_tieMax;
				parameters["repeats"] = m_repeats / 100.0;
				parameters["jumps"] = m_jumps;
				parameters["pitch"] = basePitch();
			}
			addSelection();
		}
		else if (kind == "shape")
		{
			parameters["shape"] = attribute(target, "shape");
			parameters["stepAmount"] = m_shapeAmount;
			parameters["pitchSpread"] = m_shapeSpread;
			parameters["pitch"] = basePitch();
			addSelection();
		}
		else if (kind == "voices")
		{
			parameters["action"] = attribute(target, "action");
			addSelection();
		}
		else if (kind == "variation")
		{
			parameters["amount"] = m_variation;
			addSelection();
		}
		else if (kind == "density")
		{
			parameters["density"] = m_densityAmount / 100.0;
			addSelection();
		}
		else
		{
			return;
		}
		sendGenerator(std::move(parameters));
	}

	void PatternEditor::flushEuclidean()
	{
		if (waiting() || !m_pattern.is_object())
			return;
		if (lane(m_lane) == nullptr)
		{
			m_pendingPulses.reset();
			m_pendingRotation = 0;
			return;
		}
		const int gesture = std::exchange(m_pendingGesture, 0);
		if (m_pendingPulses.has_value())
		{
			const int pulses = *m_pendingPulses;
			m_pendingPulses.reset();
			m_pendingRotation = 0;
			sendGenerator(
				{{"generator", "euclidean"}, {"lane", m_lane}, {"pulses", pulses}, {"rotation", m_euclideanRotation}},
				gesture);
			return;
		}
		if (m_pendingRotation != 0)
		{
			const int rotation = std::exchange(m_pendingRotation, 0);
			sendGenerator({{"generator", "euclidean"}, {"lane", m_lane}, {"rotation", rotation}}, gesture);
		}
	}

	void PatternEditor::sendGenerator(Json parameters, int gesture)
	{
		if (!m_pattern.is_object())
			return;
		parameters["pattern"] = m_pattern.at("id");
		const Json sent = {{"pattern", m_pattern.at("id")}};
		m_sent = sent;
		m_answered = 0;
		const bool transaction = gesture != 0;
		const auto done = [this, alive = std::weak_ptr<bool>(m_alive), sent, transaction](const engine::Result& result)
		{
			if (alive.expired() || m_sent != sent)
				return;
			m_answered = m_binding.handed();
			m_sent = nullptr;
			if (result.ok())
			{
				const Json& payload = transaction ? result.value.at("results").at(0) : result.value;
				m_sent = payload.at("pattern");
				m_sent["pattern"] = m_sent.at("id");
				m_sent.erase("id");
				if (payload.contains("selection"))
				{
					m_selection.clear();
					for (const Json& each : payload.at("selection"))
						m_selection.emplace(each.at("pitch").get<int>(), each.at("index").get<int>());
				}
			}
			if (m_gesture == Gesture::None)
				load();
			flushEuclidean();
		};
		if (transaction)
		{
			const Json step = {{"command", "pattern.generate"}, {"parameters", std::move(parameters)}};
			m_binding.sendStep(
				gesture, m_stepOwner + "euclidean", m_strings.text("pattern.generateSteps"), Json::array({step}), done);
		}
		else
		{
			m_binding.send("pattern.generate", std::move(parameters), done);
		}
		refresh();
	}

	void PatternEditor::updateInspector(Rml::Element& inspector) const
	{
		const auto field = [&inspector](const char* name, const std::string& value)
		{
			Rml::Element* element = inspector.QuerySelector(std::string("[pattern-setting=") + name + "]");
			if (element != nullptr && attribute(*element, "value") != value)
				element->SetAttribute("value", value);
		};
		field("pulses", std::to_string(m_euclideanPulses));
		field("rotation", std::to_string(m_euclideanRotation));
		field("drumDensity", std::to_string(m_drumDensity));
		field("shapeAmount", std::to_string(m_shapeAmount));
		field("shapeSpread", std::to_string(m_shapeSpread));
		field("ties", std::to_string(m_ties));
		field("tieMin", std::to_string(m_tieMin));
		field("tieMax", std::to_string(m_tieMax));
		field("repeats", std::to_string(m_repeats));
		field("jumps", std::to_string(m_jumps));
		field("densityAmount", std::to_string(m_densityAmount));
		Rml::Element* instrument = inspector.QuerySelector("select[pattern-setting=instrument]");
		if (instrument != nullptr)
		{
			widgets::Options options;
			for (const auto& [name, labelId] : g_instruments)
				options.emplace_back(name, m_strings.text(labelId));
			widgets::fill(*instrument, options, m_instrument);
		}
	}

	std::string PatternEditor::laneGeneratorRml() const
	{
		static constexpr std::array<std::pair<const char*, int>, 3> ordinals = {
			{{"pattern.second", 2}, {"pattern.third", 3}, {"pattern.fourth", 4}}};
		std::string every;
		for (const auto& [labelId, value] : ordinals)
		{
			const std::string ordinal = m_strings.text(labelId);
			every += button("", R"(pattern-generator="every" every=")" + std::to_string(value) + R"(")",
				m_strings.text("pattern.addEveryTip", {{"ordinal", ordinal}}), ordinal);
		}
		std::string rml =
			inspectorRow(m_strings.text("pattern.addEvery"), R"(<div class="inspector-buttons">)" + every + "</div>");
		rml += inspectorRow(m_strings.text("pattern.nudge"),
			R"(<div class="inspector-buttons">)" +
				button("", R"(pattern-generator="nudge" direction="left")", m_strings.text("pattern.nudgeLeftTip"),
					m_strings.text("pattern.left")) +
				button("", R"(pattern-generator="nudge" direction="right")", m_strings.text("pattern.nudgeRightTip"),
					m_strings.text("pattern.right")) +
				"</div>");
		rml += inspectorRow(m_strings.text("pattern.euclidean"),
			button("", R"(pattern-generator="euclidean")", m_strings.text("pattern.euclidean"),
				m_strings.text("pattern.euclidean")));
		rml += fieldRow(m_strings.text("pattern.euclideanPulses"), "pulses", m_euclideanPulses, 1, 128);
		rml += fieldRow(m_strings.text("pattern.euclideanRotation"), "rotation", m_euclideanRotation, 0, 127);
		return rml;
	}

	std::string PatternEditor::inspectorRml() const
	{
		const std::string mode = m_pattern.at("mode").get<std::string>();
		const auto section = [this](const std::string& name, const std::string& title, const std::string& body)
		{
			return R"(<div class="inspector-section)" + std::string(m_collapsed.count(name) != 0 ? " collapsed" : "") +
				R"(" section=")" + name + R"("><button class="section-header" title=")" + encode(title) + R"(">)" +
				encode(title) + R"(</button><div class="section-body">)" + body + "</div></div>";
		};
		std::string rml;
		if (mode == "drum")
		{
			rml += section("laneGenerators", m_strings.text("pattern.generateSteps"), laneGeneratorRml());
			std::string body = fieldRow(m_strings.text("pattern.density"), "drumDensity", m_drumDensity, 0, 100);
			body += inspectorRow(m_strings.text("pattern.instrument"),
				R"(<select pattern-setting="instrument" title=")" + encode(m_strings.text("pattern.instrument")) +
					R"("/>)");
			body += R"(<div class="inspector-buttons">)" +
				button("", R"(pattern-generator="randomize")", m_strings.text("pattern.randomize"),
					m_strings.text("pattern.randomize")) +
				"</div>";
			rml += section("drumRandomize", m_strings.text("pattern.randomization"), body);
		}
		else
		{
			// Shapes (pp. 908-909).
			std::string shapes = fieldRow(m_strings.text("pattern.stepAmount"), "shapeAmount", m_shapeAmount, 1, 128);
			shapes += fieldRow(m_strings.text("pattern.pitchSpread"), "shapeSpread", m_shapeSpread, 0, 24);
			shapes += R"(<div class="inspector-buttons">)";
			for (const auto& [name, labelId] : g_shapes)
			{
				const std::string label = m_strings.text(labelId);
				shapes += button("", std::string(R"(pattern-generator="shape" shape=")") + name + "\"", label, label);
			}
			shapes += "</div>";
			rml += section("shapes", m_strings.text("pattern.shapes"), shapes);

			// Randomization (pp. 908-909, 918).
			std::string randomization = fieldRow(m_strings.text("pattern.ties"), "ties", m_ties, 0, 100);
			randomization += inspectorRow(m_strings.text("pattern.tieRange"),
				valueFieldControl(m_strings.text("pattern.tieMin"), "tieMin", m_tieMin, 1, 128) +
					valueFieldControl(m_strings.text("pattern.tieMax"), "tieMax", m_tieMax, 1, 128));
			randomization += fieldRow(m_strings.text("pattern.repeats"), "repeats", m_repeats, 0, 100);
			randomization += fieldRow(m_strings.text("pattern.jumps"), "jumps", m_jumps, 0, 24);
			randomization += R"(<div class="inspector-buttons">)" +
				button("", R"(pattern-generator="randomize")", m_strings.text("pattern.randomize"),
					m_strings.text("pattern.randomize")) +
				"</div>";
			rml += section("melodicRandomize", m_strings.text("pattern.randomization"), randomization);

			// Edit section (pp. 903, 909): Tie, Split, Legato and the doubling functions, of the selected steps or all.
			const std::string edits = R"(<div class="inspector-buttons">)" +
				button("", R"(pattern-edit="tie")", m_strings.text("pattern.tieTip"), m_strings.text("pattern.tie")) +
				button("", R"(pattern-edit="split")", m_strings.text("pattern.splitTip"),
					m_strings.text("pattern.split")) +
				button("", R"(pattern-edit="legato")", m_strings.text("pattern.applyLegato"),
					m_strings.text("pattern.applyLegato")) +
				button("", R"(pattern-edit="removeLegato")", m_strings.text("pattern.removeLegato"),
					m_strings.text("pattern.removeLegato")) +
				button("", R"(pattern-edit="doubleResolution")", m_strings.text("pattern.doubleResolutionTip"),
					m_strings.text("pattern.doubleResolution")) +
				button("", R"(pattern-edit="doubleLength")", m_strings.text("pattern.doubleLengthTip"),
					m_strings.text("pattern.doubleLength")) +
				"</div>";
			rml += section("edit", m_strings.text("pattern.edit"), edits);

			// Voices (p. 912), poly mode only.
			if (mode == "poly")
			{
				const std::string voices = R"(<div class="inspector-buttons">)" +
					button("", R"(pattern-generator="voices" action="add")", m_strings.text("pattern.addVoice"),
						m_strings.text("pattern.addVoice")) +
					button("", R"(pattern-generator="voices" action="remove")", m_strings.text("pattern.removeVoice"),
						m_strings.text("pattern.removeVoice")) +
					"</div>";
				rml += section("voices", m_strings.text("pattern.voices"), voices);
			}
			// Variation (pp. 912, 923).
			std::string variation = inspectorRow(m_strings.text("pattern.amount"),
				R"(<slider pattern-setting="variation" min="0" max="1" step="0.05" value=")" +
					widgets::format(static_cast<float>(m_variation)) + R"(" title=")" +
					encode(m_strings.text("pattern.variation")) + R"("/>)");
			variation += R"(<div class="inspector-buttons">)" +
				button("", R"(pattern-generator="variation")", m_strings.text("pattern.variation"),
					m_strings.text("pattern.vary")) +
				"</div>";
			rml += section("variation", m_strings.text("pattern.variation"), variation);
			// Density (p. 912).
			std::string density =
				fieldRow(m_strings.text("pattern.amount"), "densityAmount", m_densityAmount, -100, 100);
			density += R"(<div class="inspector-buttons">)" +
				button("", R"(pattern-generator="density")", m_strings.text("pattern.density"),
					m_strings.text("pattern.apply")) +
				"</div>";
			rml += section("density", m_strings.text("pattern.density"), density);
			if (mode == "poly")
				rml += section("laneGenerators", m_strings.text("pattern.laneControls"), laneGeneratorRml());
		}
		return R"(<div class="pattern-inspector)" + std::string(m_inspector ? "" : " hidden") + R"(">)" + rml +
			"</div>";
	}

	void PatternEditor::choose(Rml::Element& item)
	{
		if (item.HasAttribute("pattern-context"))
		{
			contextAction(attribute(item, "pattern-context"), item);
		}
		else if (item.HasAttribute("pattern-id"))
		{
			m_binding.send("midiPart.set", {{"part", m_part}, {"pattern", std::stoull(attribute(item, "pattern-id"))}});
		}
		else if (item.HasAttribute("pattern-action"))
		{
			const std::string action = attribute(item, "pattern-action");
			const Json id = m_pattern.is_object() ? m_pattern.at("id") : Json(nullptr);
			if (action == "new")
				m_binding.send("pattern.add",
					{{"part", m_part}, {"mode", m_pattern.is_object() ? m_pattern.at("mode") : Json("drum")}});
			else if (action == "duplicate" && !id.is_null())
				m_binding.send("pattern.add", {{"part", m_part}, {"copy", id}});
			else if (action == "remove" && !id.is_null())
				m_binding.send("pattern.remove", {{"pattern", id}});
			else if (action == "convert" && !id.is_null())
				m_binding.send("pattern.convert", {{"part", m_part}});
		}
		else if (item.HasAttribute("length"))
		{
			set({{"length", std::stoi(attribute(item, "length"))}});
		}
		else if (item.HasAttribute("resolution"))
		{
			set({{"resolution", attribute(item, "resolution")}});
		}
		else if (item.HasAttribute("direction"))
		{
			set({{"direction", attribute(item, "direction")}});
		}
	}

	void PatternEditor::contextPress(Rml::Event& event)
	{
		Rml::Element* target = event.GetTargetElement();
		const Rml::Element* root = m_root.get();
		if (target == nullptr || root == nullptr || !m_pattern.is_object())
			return;
		const std::optional<int> pitch = numberOf(target, "pitch", root);
		if (!pitch)
			return;
		m_contextPitch = *pitch;
		m_contextIndex = -1;
		if (within(target, "pattern-step", root))
		{
			if (const std::optional<int> index = numberOf(target, "index", root); index.has_value())
			{
				const Json* covering = step(*pitch, *index, true);
				if (covering != nullptr)
				{
					const int start = covering->at("index").get<int>();
					m_contextIndex = start;
					m_lane = *pitch;
					if (m_selection.count({*pitch, start}) == 0)
					{
						m_selection.clear();
						m_selection.insert({*pitch, start});
					}
				}
				else
				{
					m_lane = *pitch;
					m_contextIndex = *index;
				}
			}
		}
		else
		{
			m_lane = *pitch;
		}
		refresh();
		fillMenus();
	}

	void PatternEditor::contextAction(const std::string& action, const Rml::Element& item)
	{
		if (!m_pattern.is_object() || (waiting() && action != "select" && action != "draw"))
			return;
		const int pitch = m_contextPitch >= 0 ? m_contextPitch : m_lane;
		if (action == "select" || action == "draw")
		{
			m_tool = action;
			refresh();
		}
		else if (action == "copy")
		{
			copySelection(false);
		}
		else if (action == "cut")
		{
			copySelection(true);
		}
		else if (action == "paste")
		{
			// At the cell clicked; a right click on the lane's controls has none and uses the selection or the lane's
			// first cell.
			if (m_contextIndex >= 0 && pitch >= 0)
			{
				pasteSteps(pitch, m_contextIndex);
			}
			else
			{
				const std::pair<int, int> at = pasteAnchor();
				pasteSteps(at.first, at.second);
			}
		}
		else if (action == "delete")
		{
			removeSelected();
		}
		else if (action == "duplicate")
		{
			duplicateSelection();
		}
		else if (action == "tie")
		{
			tie(false);
		}
		else if (action == "split")
		{
			tie(true);
		}
		else if (action == "legato")
		{
			applyLegato(false);
		}
		else if (action == "removeLegato")
		{
			applyLegato(true);
		}
		else if (action == "clearLane")
		{
			clearLane(pitch);
		}
		else if (action == "clearPattern")
		{
			clearPattern();
		}
		else if (action == "doubleLaneResolution")
		{
			doubleLaneResolution(pitch);
		}
		else if (action == "doubleResolution")
		{
			doubleLength(true);
		}
		else if (action == "doubleLength")
		{
			doubleLength(false);
		}
		else if (action == "removeLane")
		{
			if (m_pattern.is_object() && m_pattern.at("mode") == "drum" && lane(pitch) != nullptr)
			{
				m_lane = pitch;
				Json& lanes = m_pattern.at("lanes");
				lanes.erase(std::remove_if(lanes.begin(), lanes.end(),
								[pitch](const Json& each) { return each.at("pitch") == pitch; }),
					lanes.end());
				sendLanes("Remove step lane");
			}
		}
		else if (action == "copyToLane")
		{
			copyStepsToLane(pitch, std::stoi(attribute(item, "pitch")));
		}
		else if (action == "renameLane")
		{
			startRename(pitch);
		}
		else if (action == "sortLanes")
		{
			sortLanes();
		}
	}

	std::string PatternEditor::contextMenuRml(bool stepMenu) const
	{
		if (!m_pattern.is_object())
			return {};
		const std::string mode = m_pattern.at("mode").get<std::string>();
		const int pitch = m_contextPitch >= 0 ? m_contextPitch : m_lane;
		const Json* found = lane(pitch);
		const bool hasLane = found != nullptr;
		const bool hasSelection = !m_selection.empty();
		const auto item = [this](const std::string& action, const std::string& labelId, bool enabled = true)
		{
			return R"(<menuitem pattern-context=")" + action + R"(")" + (enabled ? "" : R"( disabled="")") + ">" +
				encode(m_strings.text(labelId)) + "</menuitem>";
		};
		const auto toggle = [this](const std::string& action, const std::string& labelId, bool checked)
		{
			return R"(<menuitem type="toggle" pattern-context=")" + action + R"(")" +
				(checked ? R"( checked="")" : "") + ">" + encode(m_strings.text(labelId)) + "</menuitem>";
		};
		std::string rml = toggle("select", "pattern.toolSelect", m_tool == "select") +
			toggle("draw", "pattern.toolDraw", m_tool == "draw");
		rml += "<menuseparator/>";
		if (mode == "drum" || mode == "poly")
		{
			std::string lanes;
			for (const Json& each : m_pattern.at("lanes"))
			{
				const int other = each.at("pitch").get<int>();
				if (other == pitch)
					continue;
				const std::string name = !each.value("name", std::string()).empty() ? each.at("name").get<std::string>()
																					: engine::midi::pitchName(other);
				lanes += R"(<menuitem pattern-context="copyToLane" pitch=")" + std::to_string(other) +
					R"(" data-i18n-user="">)" + encode(name) + "</menuitem>";
			}
			if (!lanes.empty())
				rml += R"(<menuitem submenu="copyToLane"><span>)" + encode(m_strings.text("pattern.copyToLane")) +
					R"(</span><menu>)" + lanes + "</menu></menuitem>";
			else
				rml += R"(<menuitem submenu="copyToLane" disabled=""><span>)" +
					encode(m_strings.text("pattern.copyToLane")) + "</span><menu/></menuitem>";
			rml += item("doubleLaneResolution", "pattern.doubleLaneResolution", hasLane);
		}
		if (mode == "drum")
			rml += item("removeLane", "pattern.removeLaneTip", hasLane);
		rml += item("clearLane", "pattern.clearLane", hasLane && !found->at("steps").empty());
		rml += "<menuseparator/>" + item("doubleResolution", "pattern.doubleResolutionTip") +
			item("doubleLength", "pattern.doubleLengthTip") + item("clearPattern", "pattern.clearPattern");
		rml += "<menuseparator/>" + item("cut", "menu.edit.cut", hasSelection && m_tool == "select") +
			item("copy", "menu.edit.copy", hasSelection && m_tool == "select") +
			item("paste", "menu.edit.paste", !m_clipboard.empty() && m_tool == "select") +
			item("delete", "menu.edit.delete", hasSelection && m_tool == "select") +
			item("duplicate", "menu.edit.duplicate", hasSelection && m_tool == "select");
		rml += "<menuseparator/>" + item("tie", "pattern.tieTip") + item("split", "pattern.splitTip") +
			item("legato", "pattern.applyLegato") + item("removeLegato", "pattern.removeLegato");
		if (!stepMenu && mode == "drum")
			rml += "<menuseparator/>" + item("renameLane", "pattern.renameLane", hasLane) +
				item("sortLanes", "pattern.sortLanes");
		return rml;
	}

	void PatternEditor::fillMenus()
	{
		for (const Rml::ObserverPtr<Rml::Element>& observed : m_menus)
			if (Rml::Element* menu = observed.get())
			{
				const Rml::String id = menu->GetId();
				if (id == "pattern-lane-menu")
					menu->SetInnerRML(contextMenuRml(false));
				else if (id == "pattern-step-menu")
					menu->SetInnerRML(contextMenuRml(true));
			}
	}

	std::string PatternEditor::barsRml() const
	{
		const Parameter& parameter = parameterOf(m_parameter);
		std::string rml;
		for (int index = 0; m_lane >= 0 && index < laneLength(m_lane); ++index)
		{
			rml += R"(<div class="pattern-bar-cell" index=")" + std::to_string(index) + R"(">)";
			if (const Json* found = step(m_lane, index); found != nullptr)
			{
				const double value = found->value(parameter.name, parameter.fallback);
				const double share = (value - parameter.low) / (parameter.high - parameter.low);
				rml += R"(<div class="pattern-bar" style="height: )" +
					std::to_string(std::clamp(share, 0.0, 1.0) * 100.0) + R"(%;"/>)";
			}
			rml += "</div>";
		}
		return rml;
	}

	void PatternEditor::refresh()
	{
		Rml::Element* root = m_root.get();
		if (root == nullptr || !m_pattern.is_object())
			return;
		// The elements stay: those under the mouse, so that a gesture's mouseup reaches them, and the target of the
		// event being handled, which the views around the editor hear after it.
		Rml::ElementList cells;
		root->GetElementsByClassName(cells, "pattern-step");
		for (Rml::Element* cell : cells)
		{
			const int pitch = numberOf(cell, "pitch", root).value_or(-1);
			const int index = std::stoi(attribute(*cell, "index"));
			const Json* covering = step(pitch, index, true);
			const bool starts = covering != nullptr && covering->at("index") == index;
			cell->SetClass("on", starts);
			cell->SetClass("tied", covering != nullptr && !starts);
			cell->SetClass(
				"selected", covering != nullptr && m_selection.count({pitch, covering->at("index").get<int>()}) != 0);
		}
		Rml::ElementList lanes;
		root->GetElementsByClassName(lanes, "pattern-lane");
		for (Rml::Element* each : lanes)
		{
			const int pitch = numberOf(each, "pitch", root).value_or(-1);
			each->SetClass("selected", pitch == m_lane);
			const Json* found = lane(pitch);
			for (const char* key : {"mute", "solo"})
				if (Rml::Element* toggle = each->QuerySelector(std::string(".pattern-lane-") + key))
					toggle->SetClass("checked", found != nullptr && found->value(key, false));
		}
		Rml::ElementList buttons;
		root->GetElementsByTagName(buttons, "button");
		for (Rml::Element* each : buttons)
			if (each->HasAttribute("pattern-tool"))
				each->SetClass("checked", attribute(*each, "pattern-tool") == m_tool);
			else if (each->HasAttribute("parameter"))
				each->SetClass("checked", attribute(*each, "parameter") == m_parameter);
		if (Rml::Element* stepInputButton = root->QuerySelector("#pattern-step-input"))
			stepInputButton->SetClass("checked", m_stepInput);
		showStepInputCursor();
		updateRandomize(*root);
		if (Rml::Element* bars = root->QuerySelector(".pattern-bars .pattern-lane-steps"))
		{
			if (m_gesture != Gesture::Values)
			{
				bars->SetInnerRML(barsRml());
			}
			else
			{
				Rml::ElementList found;
				bars->GetElementsByClassName(found, "pattern-bar");
				const Parameter& parameter = parameterOf(m_parameter);
				for (Rml::Element* bar : found)
					if (const Json* each = step(m_lane, numberOf(bar, "index", root).value_or(-1)); each != nullptr)
					{
						const double value = each->value(parameter.name, parameter.fallback);
						bar->SetProperty(Rml::PropertyId::Height,
							Rml::Property(
								static_cast<float>(
									std::clamp((value - parameter.low) / (parameter.high - parameter.low), 0.0, 1.0) *
									100.0),
								Rml::Unit::PERCENT));
					}
			}
		}
		if (Rml::Context* context = root->GetContext())
			context->RequestNextUpdate(0);
	}

	void PatternEditor::render()
	{
		Rml::Element* root = m_root.get();
		if (root == nullptr)
			return;
		// Pattern Management (p. 899): the track's patterns, then New, Duplicate, Remove and Convert.
		uint64_t track = 0;
		for (const Json& part : m_project.value("midiParts", Json::array()))
			if (part.at("id") == m_part)
				track = part.at("track").get<uint64_t>();
		std::string items;
		for (const Json& each : m_project.value("patterns", Json::array()))
			if (each.at("track") == track)
				items += R"(<menuitem type="toggle" data-i18n-user="" pattern-id=")" +
					std::to_string(each.at("id").get<uint64_t>()) + R"(">)" +
					encode(each.at("name").get<std::string>()) + "</menuitem>";
		items += R"(<menuseparator/><menuitem pattern-action="new">)" + encode(m_strings.text("pattern.newPattern")) +
			"</menuitem>";
		if (m_pattern.is_object())
			items += R"(<menuitem pattern-action="duplicate">)" + encode(m_strings.text("pattern.duplicatePattern")) +
				R"(</menuitem><menuitem pattern-action="remove">)" + encode(m_strings.text("pattern.removePattern")) +
				R"(</menuitem><menuitem pattern-action="convert">)" + encode(m_strings.text("pattern.convertPattern")) +
				"</menuitem>";
		const std::string managementTitle = m_strings.text("pattern.patternManagement");
		std::string toolbar;
		if (m_pattern.is_object())
			toolbar += userButton("", R"(id="pattern-select" menu="pattern-menu")", managementTitle,
				m_pattern.at("name").get<std::string>());
		else
			toolbar += button(
				"", R"(id="pattern-select" menu="pattern-menu")", managementTitle, m_strings.text("pattern.noPattern"));
		if (!m_pattern.is_object())
		{
			m_inspectorMode.clear();
			root->SetInnerRML(R"(<div class="toolbar pattern-editor-toolbar">)" + toolbar +
				R"(</div><div class="pattern-editor-empty">)" + encode(m_strings.text("pattern.empty")) +
				R"(<button id="pattern-new-drum">)" + encode(m_strings.text("pattern.newDrum")) +
				R"(</button><button id="pattern-new-melodic">)" + encode(m_strings.text("pattern.newMelodic")) +
				"</button></div>)");
		}
		else
		{
			const std::string mode = m_pattern.at("mode").get<std::string>();
			toolbar += R"(<span class="separator"/>)";
			for (const auto& [name, labelId] : g_modes)
			{
				const std::string label = m_strings.text(labelId);
				toolbar += button("pattern-mode", std::string(R"(pattern-mode=")") + name + "\"",
					m_strings.text("pattern.modeTip", {{"mode", label}}), label, mode == name);
			}
			toolbar += R"(<span class="separator"/>)";
			for (const auto& [name, labelId] : g_tools)
			{
				const std::string label = m_strings.text(labelId);
				toolbar += button(
					"pattern-tool", std::string(R"(pattern-tool=")") + name + "\"", label, label, m_tool == name);
			}
			toolbar += button("", R"(id="pattern-inspector-toggle")", m_strings.text("pattern.inspectorTip"),
				m_strings.text("pattern.inspector"), m_inspector);
			if (mode != "drum")
			{
				const std::string label = m_strings.text("pattern.stepInput");
				toolbar += button("", R"(id="pattern-step-input")", label, label, m_stepInput);
			}
			std::string direction;
			for (const auto& [name, labelId] : g_directions)
				if (m_pattern.at("direction") == name)
					direction = m_strings.text(labelId);
			toolbar += R"(<span class="separator"/>)" +
				button("", R"(id="pattern-length" menu="pattern-length-menu")", m_strings.text("pattern.numberOfSteps"),
					m_strings.plural("pattern.steps", static_cast<uint64_t>(m_pattern.at("length").get<int>()))) +
				userButton("", R"(id="pattern-resolution" menu="pattern-resolution-menu")",
					m_strings.text("pattern.stepResolution"), m_pattern.at("resolution").get<std::string>()) +
				button("", R"(id="pattern-direction" menu="pattern-direction-menu")",
					m_strings.text("pattern.playDirection"), direction) +
				button("", R"(id="pattern-double-length")", m_strings.text("pattern.doubleLengthTip"),
					m_strings.text("pattern.doubleLength")) +
				button("", R"(id="pattern-double-resolution")", m_strings.text("pattern.doubleResolutionTip"),
					m_strings.text("pattern.doubleResolution")) +
				button("", R"(id="pattern-tie")", m_strings.text("pattern.tieTip"), m_strings.text("pattern.tie")) +
				button(
					"", R"(id="pattern-split")", m_strings.text("pattern.splitTip"), m_strings.text("pattern.split"));
			if (mode == "drum")
				toolbar += button("", R"(id="pattern-add-lane")", m_strings.text("pattern.addLaneTip"),
							   m_strings.text("pattern.addLane")) +
					button("", R"(id="pattern-remove-lane")", m_strings.text("pattern.removeLaneTip"),
						m_strings.text("pattern.removeLane"));

			std::string body = R"(<div class="pattern-editor-body">)";
			for (const int pitch : rows())
			{
				const Json* found = lane(pitch);
				const std::string name = found != nullptr && !found->value("name", std::string()).empty()
					? found->at("name").get<std::string>()
					: engine::midi::pitchName(pitch);
				body += R"(<div class="pattern-lane)" + std::string(pitch == m_lane ? " selected" : "") +
					(engine::midi::pitchName(pitch).find('#') != std::string::npos ? " black" : "") +
					(pitch == m_renaming ? " renaming" : "") + R"(" pitch=")" + std::to_string(pitch) +
					R"(" contextmenu="pattern-lane-menu"><div class="pattern-lane-controls">)";
				if (found != nullptr)
					body += button("pattern-lane-mute", "", m_strings.text("pattern.mute"),
								m_strings.text("pattern.muteShort"), found->value("mute", false)) +
						button("pattern-lane-solo", "", m_strings.text("pattern.solo"),
							m_strings.text("pattern.soloShort"), found->value("solo", false));
				body += R"(<span class="pattern-lane-name" data-i18n-user="">)" + encode(name) + "</span>";
				if (mode == "drum")
					body += R"(<input type="text" class="pattern-lane-name-field" data-i18n-user="" value=")" +
						encode(name) + R"("/>)";
				body += R"(</div><div class="pattern-lane-steps">)";
				const int length = laneLength(pitch);
				for (int index = 0; index < length; ++index)
				{
					const Json* covering = step(pitch, index, true);
					std::string classes = "pattern-step";
					if (covering != nullptr)
						classes += covering->at("index") == index ? " on" : " tied";
					if (covering != nullptr && m_selection.count({pitch, covering->at("index").get<int>()}) != 0)
						classes += " selected";
					if (index % 4 == 0)
						classes += " beat";
					if (m_stepInput && index == m_stepPosition)
						classes += " step-input";
					body += R"(<div class=")" + classes + R"(" index=")" + std::to_string(index) +
						R"(" contextmenu="pattern-step-menu"/>)";
				}
				body += "</div></div>";
			}
			body += "</div>";

			// The parameter lane (p. 928): the selected lane's steps' values of the parameter chosen, and
			// Randomize Parameter's range and button (p. 929).
			const Parameter& parameter = parameterOf(m_parameter);
			const size_t randomizeIndex = parameterIndexOf(m_parameter);
			const int decimals = parameter.whole ? 0 : 2;
			const float randomizeStep = parameter.whole ? 1.0F : 0.01F;
			const auto randomizeField = [&](const char* key, double value, const char* titleId)
			{
				return R"(<valuefield pattern-randomize=")" + std::string(key) + R"(" min=")" +
					widgets::format(static_cast<float>(parameter.low), decimals) + R"(" max=")" +
					widgets::format(static_cast<float>(parameter.high), decimals) + R"(" step=")" +
					widgets::format(randomizeStep, 2) + R"(" decimals=")" + std::to_string(decimals) + R"(" value=")" +
					widgets::format(static_cast<float>(value), decimals) + R"(" title=")" +
					encode(m_strings.text(titleId)) + R"("/>)";
			};
			std::string lane = R"(<div class="pattern-parameter-lane"><div class="toolbar pattern-parameters">)";
			for (const Parameter& each : g_parameters)
			{
				const std::string label = m_strings.text(each.labelId);
				lane += button("pattern-parameter", std::string(R"(parameter=")") + each.name + "\"", label, label,
					m_parameter == each.name);
			}
			lane += R"(<span class="separator"/>)" +
				randomizeField("minimum", m_randomize.at(randomizeIndex).first, "pattern.randomizeMin") +
				randomizeField("maximum", m_randomize.at(randomizeIndex).second, "pattern.randomizeMax") +
				button("", R"(id="pattern-randomize-parameter")", m_strings.text("pattern.randomizeParameter"),
					m_strings.text("pattern.randomizeParameter"));
			lane += R"(</div><div class="pattern-bars"><div class="pattern-lane-controls"/>)"
					R"(<div class="pattern-lane-steps">)";
			lane += barsRml();
			lane += "</div></div></div>";
			Rml::Element* inspector = root->QuerySelector(".pattern-inspector");
			if (inspector == nullptr || m_inspectorMode != mode)
			{
				root->SetInnerRML(R"(<div class="toolbar pattern-editor-toolbar">)" + toolbar +
					R"(</div><div class="pattern-editor-main">)" + inspectorRml() +
					R"(<div class="pattern-editor-content">)" + body + lane + "</div></div>");
				m_inspectorMode = mode;
				inspector = root->QuerySelector(".pattern-inspector");
			}
			else
			{
				Rml::Element* bar = root->QuerySelector(".pattern-editor-toolbar");
				if (bar != nullptr)
					bar->SetInnerRML(toolbar);
				Rml::Element* shown = root->QuerySelector(".pattern-editor-content");
				if (shown != nullptr)
					shown->SetInnerRML(body + lane);
			}
			if (inspector != nullptr)
			{
				inspector->SetClass("hidden", !m_inspector);
				updateInspector(*inspector);
			}
		}
		for (const Rml::ObserverPtr<Rml::Element>& observed : m_menus)
		{
			Rml::Element* menu = observed.get();
			if (menu == nullptr)
				continue;
			if (menu->GetId() == "pattern-menu")
			{
				menu->SetInnerRML(items);
				continue;
			}
			for (int i = 0; i < menu->GetNumChildren(); ++i)
			{
				Rml::Element* item = menu->GetChild(i);
				if (!m_pattern.is_object())
					break;
				if (item->HasAttribute("length"))
					setChecked(*item, std::to_string(m_pattern.at("length").get<int>()) == attribute(*item, "length"));
				else if (item->HasAttribute("resolution"))
					setChecked(*item, m_pattern.at("resolution") == attribute(*item, "resolution"));
				else if (item->HasAttribute("direction"))
					setChecked(*item, m_pattern.at("direction") == attribute(*item, "direction"));
			}
		}
		if (Rml::ElementDocument* menuOwner = root->GetOwnerDocument())
			if (const Rml::Element* menu = menuOwner->GetElementById("pattern-menu");
				menu != nullptr && m_pattern.is_object())
				for (int i = 0; i < menu->GetNumChildren(); ++i)
					if (Rml::Element* item = menu->GetChild(i); item->HasAttribute("pattern-id"))
						setChecked(*item,
							attribute(*item, "pattern-id") == std::to_string(m_pattern.at("id").get<uint64_t>()));
		updateRandomize(*root);
		if (Rml::Context* context = root->GetContext())
			context->RequestNextUpdate(0);
	}
}
