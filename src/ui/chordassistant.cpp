// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/chordassistant.h"

#include "platform/log.h"
#include "ui/transposetrack.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <RmlUi/Core/Elements/ElementFormControlInput.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <exception>
#include <functional>
#include <map>

namespace gnubase::ui
{
	using engine::Json;
	using engine::midi::ChordSymbol;

	namespace
	{
		constexpr std::array<std::pair<const char*, const char*>, 6> g_chordTypeIds = {
			{{"maj", "chordPads.typeMaj"}, {"min", "chordPads.typeMin"}, {"dim", "chordPads.typeDim"},
				{"aug", "chordPads.typeAug"}, {"sus2", "chordPads.typeSus2"}, {"sus4", "chordPads.typeSus4"}}};
		constexpr std::array<std::pair<const char*, const char*>, 10> g_tensionIds = {
			{{"6", "chordPads.tension6"}, {"7", "chordPads.tension7"}, {"maj7", "chordPads.tensionMaj7"},
				{"9", "chordPads.tension9"}, {"11", "chordPads.tension11"}, {"13", "chordPads.tension13"},
				{"b9", "chordPads.tensionFlat9"}, {"#9", "chordPads.tensionSharp9"},
				{"#11", "chordPads.tensionSharp11"}, {"b13", "chordPads.tensionFlat13"}}};

		constexpr std::array<Rml::EventId, 4> g_events = {
			Rml::EventId::Mousedown, Rml::EventId::Click, Rml::EventId::Change, Rml::EventId::Keydown};
		constexpr const char* g_textField = "chord-editor-text";

		constexpr const char* g_undefined = "X"; // an undefined chord's name

		std::string encode(const std::string& text)
		{
			return Rml::StringUtilities::EncodeRml(text);
		}

		void setClass(Rml::Element* element, const char* name, bool set)
		{
			if (element != nullptr && element->IsClassSet(name) != set)
				element->SetClass(name, set);
		}

		void setFlag(Rml::Element* element, const char* name, bool set)
		{
			if (element == nullptr || element->HasAttribute(name) == set)
				return;
			if (set)
				element->SetAttribute(name, "");
			else
				element->RemoveAttribute(name);
		}

		// The element with the attribute that an element is in or is, or null.
		const Rml::Element* withAttribute(const Rml::Element* element, const char* name)
		{
			while (element != nullptr && !element->HasAttribute(name))
				element = element->GetParentNode();
			return element;
		}

		std::string editorButton(const char* part, const std::string& value, const std::string& label, bool on)
		{
			return std::string(R"(<button class="chord-editor-button chord-editor-)") + part + R"(" part=")" + part +
				R"(" value=")" + encode(value) + '"' + (on ? R"( checked="")" : "") + ">" + encode(label) + "</button>";
		}

		std::string hint(const std::string& text)
		{
			return R"(<span class="chord-pads-hint">)" + encode(text) + "</span>";
		}
	}

	namespace chordassistant
	{
		const char* noteNameId(int key)
		{
			static constexpr std::array<const char*, 12> ids = {"chordPads.noteC", "chordPads.noteCSharp",
				"chordPads.noteD", "chordPads.noteDSharp", "chordPads.noteE", "chordPads.noteF", "chordPads.noteFSharp",
				"chordPads.noteG", "chordPads.noteGSharp", "chordPads.noteA", "chordPads.noteASharp",
				"chordPads.noteB"};
			return ids.at(static_cast<size_t>(key));
		}

		widgets::Options algorithms(const StringTable& strings)
		{
			return {
				{"cadence", strings.text("chordPads.cadence")}, {"commonNotes", strings.text("chordPads.commonNotes")}};
		}

		widgets::Options cadenceTypes(const StringTable& strings)
		{
			return {{"all", strings.text("chordPads.allFunctions")}, {"tonic", strings.text("chordPads.tonic")},
				{"subdominant", strings.text("chordPads.subdominant")},
				{"dominant", strings.text("chordPads.dominant")}};
		}

		widgets::Options modes(const StringTable& strings)
		{
			return {{"major", strings.text("chordPads.major")}, {"minor", strings.text("chordPads.minor")}};
		}

		std::string commonNotesRml(const StringTable& strings, const std::string& id)
		{
			// Up to four: no suggestion has more notes.
			return R"(<valuefield id=")" + id + R"(" value="2" min="1" max="4" step="1" decimals="0" title=")" +
				encode(strings.text("chordPads.commonNotes")) + R"("/>)";
		}

		std::string editorRml(const StringTable& strings, const ChordSymbol& chord)
		{
			const bool defined = chord.root >= 0;
			std::string rml = R"(<div class="chord-editor-row">)";
			for (int key = 0; key < 12; ++key)
				rml += editorButton("root", std::to_string(key), strings.text(noteNameId(key)), key == chord.root);
			rml += R"(</div><div class="chord-editor-row">)";
			for (const auto& [name, id] : g_chordTypeIds)
				rml += editorButton("type", name, strings.text(id), defined && chord.type == name);
			rml += R"(</div><div class="chord-editor-row">)";
			for (const auto& [tension, id] : g_tensionIds)
				rml += editorButton("tension", tension, strings.text(id),
					std::find(chord.tensions.begin(), chord.tensions.end(), tension) != chord.tensions.end());
			rml += R"(</div><div class="chord-editor-row">)" +
				editorButton("bass", "-1", strings.text("chordPads.root"), defined && chord.bass < 0);
			for (int key = 0; key < 12; ++key)
				rml += editorButton("bass", std::to_string(key),
					strings.text("chordPads.bassNote", {{"note", strings.text(noteNameId(key))}}), key == chord.bass);
			return rml + "</div>";
		}

		ChordSymbol pressed(ChordSymbol chord, const Rml::Element& button)
		{
			const auto part = button.GetAttribute<Rml::String>("part", "");
			const auto value = button.GetAttribute<Rml::String>("value", "");
			if (part == "root")
			{
				chord.root = static_cast<int>(std::strtol(value.c_str(), nullptr, 10));
			}
			else if (part == "type")
			{
				chord.type = value;
			}
			else if (part == "bass")
			{
				chord.bass = static_cast<int>(std::strtol(value.c_str(), nullptr, 10));
			}
			else if (part == "tension")
			{
				const auto found = std::find(chord.tensions.begin(), chord.tensions.end(), value);
				if (found == chord.tensions.end())
					chord.tensions.push_back(value);
				else
					chord.tensions.erase(found);
			}
			return chord;
		}

		bool isBlackKey(int pitch)
		{
			constexpr std::array<bool, 12> black = {
				false, true, false, true, false, false, true, false, true, false, true, false};
			return black.at(static_cast<size_t>(((pitch % 12) + 12) % 12));
		}

		std::string keysRml(int low, int count)
		{
			std::string rml;
			for (int pitch = low; pitch < low + count; ++pitch)
				rml += std::string(R"(<div class="chord-pads-key )") + (isBlackKey(pitch) ? "black" : "white") +
					R"(" pitch=")" + std::to_string(pitch) + R"("/>)";
			return rml;
		}

		bool userNamed(engine::midi::ScaleType type)
		{
			return !engine::midi::scaleTypeTitle(type).empty();
		}

		std::string scaleTitle(const StringTable& strings, engine::midi::ScaleType type)
		{
			if (std::string title = engine::midi::scaleTypeTitle(type); !title.empty())
				return title;
			std::string name = engine::midi::scaleTypeName(type);
			name[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(name[0])));
			const std::string id = "midiFunctions.scale" + name;
			return strings.text(id);
		}

		std::string suggestionRml(const StringTable& strings, const Json& entry, const std::string& extraClass)
		{
			const std::string chord = entry.at("chord").get<std::string>();
			std::string progressions; // the tooltip is mostly chords, so it is marked as the user's text
			for (const Json& progression : entry.value("progressions", Json::array()))
			{
				progressions += (progressions.empty() ? "" : ", ") + chord;
				for (const Json& next : progression)
					progressions += " - " + next.get<std::string>();
			}
			const std::string title = progressions.empty() ? std::string()
														   : R"( data-i18n-user="" title=")" +
					encode(strings.text("chordPads.progressions", {{"progressions", progressions}})) + '"';
			return R"(<button class="chord-suggestion )" + extraClass + R"(" chord=")" + encode(chord) + '"' + title +
				R"(><span class="chord-suggestion-chord" data-i18n-user="">)" + encode(chord) +
				R"(</span><span class="chord-suggestion-degree" data-i18n-user="">)" +
				encode(entry.value("degree", std::string())) + "</span></button>";
		}

		std::string levelClass(const Json& entry)
		{
			return "level-" + std::to_string(entry.at("level").get<int>());
		}

		std::string pageRml(
			const StringTable& strings, const std::string& page, const Json& answer, const std::string& reference)
		{
			std::string rml;
			if (page == "proximity")
			{
				// The Proximity assistant (pp. 1324, 1374): rows by distance, the farthest at the top, and the
				// reference at the bottom in the middle.
				std::map<int, std::string, std::greater<>> rows;
				for (const Json& entry : answer.at("suggestions"))
					rows[entry.at("distance").get<int>()] += suggestionRml(strings, entry, levelClass(entry));
				for (const auto& [distance, row] : rows)
					rml += R"(<div class="chord-proximity-row" distance=")" + std::to_string(distance) + R"(">)" + row +
						"</div>";
				return rml + R"(<div class="chord-proximity-reference" data-i18n-user="">)" + encode(reference) +
					"</div>";
			}
			if (page == "list")
			{
				for (const Json& entry : answer.at("suggestions"))
					rml += suggestionRml(strings, entry, levelClass(entry));
				return rml;
			}
			for (const char* ring : {"outer", "inner"})
			{
				rml += std::string(R"(<div class="chord-circle-)") + ring + R"(">)";
				for (const Json& entry : answer.at(ring))
					rml += suggestionRml(strings, entry, entry.at("degree").get<std::string>().empty() ? "" : "in-key");
				rml += "</div>";
			}
			return rml;
		}

		void clicked(std::vector<std::string>& recent, const std::string& chord)
		{
			recent.erase(std::remove(recent.begin(), recent.end(), chord), recent.end());
			recent.insert(recent.begin(), chord);
			if (recent.size() > 3)
				recent.resize(3);
		}

		void showRecent(Rml::Element& suggestions, const std::vector<std::string>& recent)
		{
			Rml::ElementList buttons;
			suggestions.GetElementsByClassName(buttons, "chord-suggestion");
			for (Rml::Element* button : buttons)
				setClass(button, "recent",
					std::find(recent.begin(), recent.end(), button->GetAttribute<Rml::String>("chord", "")) !=
						recent.end());
		}
	}

	ChordEditorPanel::ChordEditorPanel(EngineBinding& binding, const StringTable& strings, Rml::Element& element,
		std::function<GlobalEventLane*()> lane, std::function<GlobalEventLane*()> scaleLane)
		: m_binding(binding), m_strings(strings), m_lane(std::move(lane)), m_scaleLane(std::move(scaleLane)),
		  m_root(element.GetObserverPtr())
	{
		const auto button = [this](const char* attribute, const char* name, const char* titleId, const char* textId)
		{
			return std::string("<button ") + attribute + "=\"" + name + R"(" id="chord-editor-)" + name +
				R"(" title=")" + encode(m_strings.text(titleId)) + R"(">)" + encode(m_strings.text(textId)) +
				"</button>";
		};
		const auto select = [this](const char* name, const char* titleId)
		{
			return std::string(R"(<select id="chord-editor-)") + name + R"(" title=")" +
				encode(m_strings.text(titleId)) + R"("/>)";
		};
		const std::string rml = R"(<div class="chord-pads"><div class="chord-pads-toolbar">)" +
			button("action", "previous", "chordEditor.previousTip", "chordPads.previousVoicing") +
			R"(<span id="chord-editor-chord" data-i18n-user=""/>)" +
			button("action", "next", "chordEditor.nextTip", "chordPads.nextVoicing") +
			button("action", "add", "chordEditor.addTip", "chordEditor.add") +
			button("page", "editor", "chordPads.pageEditorTip", "chordPads.pageEditor") +
			button("page", "list", "chordPads.pageList", "chordPads.pageList") +
			button("page", "proximity", "chordPads.pageProximity", "chordPads.pageProximity") +
			button("page", "circle", "chordPads.pageCircle", "chordPads.pageCircle") +
			button("page", "detected", "chordEditor.detectedTip", "chordEditor.detected") +
			button("setting", "midi", "chordEditor.midiTip", "chordEditor.midi") + R"(<input type="text" id=")" +
			g_textField + R"(" class="chord-pads-field" title=")" + encode(m_strings.text("chordEditor.textTip")) +
			R"("/>)" + R"(<span id="chord-editor-audio-event" data-i18n-user=""/>)" +
			button("setting", "highlight", "chordEditor.highlightTip", "chordEditor.highlight") +
			select("reference", "chordEditor.reference") + select("algorithm", "chordPads.algorithm") +
			select("cadenceType", "chordPads.cadenceType") +
			chordassistant::commonNotesRml(m_strings, "chord-editor-commonNotes") + select("mode", "chordPads.mode") +
			R"(</div><div id="chord-editor-content" class="chord-pads-suggestions"/>)" +
			R"(<div id="chord-editor-keyboard" class="chord-pads-keyboard"/></div>)";
		element.SetInnerRML(rml);
		widgets::fill(*find("chord-editor-reference"),
			{{"previous", m_strings.text("chordEditor.previousChord")},
				{"both", m_strings.text("chordEditor.previousAndNextChord")}},
			"previous");
		widgets::fill(*find("chord-editor-algorithm"), chordassistant::algorithms(m_strings), "cadence");
		widgets::fill(*find("chord-editor-cadenceType"), chordassistant::cadenceTypes(m_strings), "all");
		widgets::fill(*find("chord-editor-mode"), chordassistant::modes(m_strings), "major");
		for (const Rml::EventId id : g_events)
			element.AddEventListener(id, this);
		if (Rml::ElementDocument* document = element.GetOwnerDocument())
		{
			document->AddEventListener(Rml::EventId::Mouseup, this);
			m_document = document->GetObserverPtr();
		}
		m_subscriptions.push_back(m_binding.on("chord.changed",
			[this](const engine::Event& event)
			{
				m_chords = event.data;
				show();
			}));
		// Undo and redo, and what else changes the events without a chord.changed of their own.
		m_subscriptions.push_back(m_binding.on("history.changed",
			[this](const engine::Event& changed)
			{
				if (!changedOnly(changed, {"channel.changed", "bus.volume.changed"})) // such as a fader's drag
					request();
			}));
		m_subscriptions.push_back(m_binding.on("project.reset", [this](const engine::Event&) { request(); }));
		// Something else may listen instead, and a removed event ends it.
		m_subscriptions.push_back(m_binding.on("chordPads.listening",
			[this](const engine::Event& event)
			{
				const Json& listening = event.data.at("listening");
				m_listening = listening.is_object() && listening.contains("chordEvent");
				setFlag(find("chord-editor-midi"), "checked", m_listening);
			}));
		show();
		request();
	}

	ChordEditorPanel::~ChordEditorPanel()
	{
		// Sending may throw, which a destructor must not pass on.
		try
		{
			if (m_auditioning)
				m_binding.send("chord.audition", {{"on", false}});
			if (m_listening)
				m_binding.send("chordPads.listen");
		}
		catch (const std::exception& error)
		{
			logging::warning("The chord editor cannot end what it plays and listens for: {}", error.what());
		}
		if (m_root)
			for (const Rml::EventId id : g_events)
				m_root->RemoveEventListener(id, this);
		if (m_document)
			m_document->RemoveEventListener(Rml::EventId::Mouseup, this);
	}

	void ChordEditorPanel::request()
	{
		m_binding.send("chord.get", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok() || m_chords == result.value)
					return;
				m_chords = result.value;
				show();
			});
	}

	void ChordEditorPanel::update()
	{
		const auto selected = [](const std::function<GlobalEventLane*()>& of)
		{
			const GlobalEventLane* lane = of ? of() : nullptr;
			return lane == nullptr || lane->selection().empty() ? uint64_t{0} : lane->selection().front();
		};
		const uint64_t chord = selected(m_lane);
		const uint64_t event = chord != 0 ? chord : selected(m_scaleLane);
		// Hidden behind another tab or with its zone, it no longer takes what is played.
		if (m_listening && (!m_root || !m_root->IsVisible(true)))
			listen(false);
		if (event == m_event)
			return;
		m_event = event;
		m_scale = event != 0 && chord == 0;
		if (m_listening)
			listen(event != 0 && !m_scale);
		show();
	}

	void ChordEditorPanel::listen(bool on)
	{
		m_listening = on && m_event != 0;
		setFlag(find("chord-editor-midi"), "checked", m_listening);
		m_binding.send("chordPads.listen", m_listening ? Json{{"chordEvent", m_event}} : Json::object());
	}

	Rml::Element* ChordEditorPanel::find(const std::string& id) const
	{
		return m_root ? m_root->GetElementById(id) : nullptr;
	}

	std::string ChordEditorPanel::value(const std::string& id) const
	{
		const Rml::Element* select = find(id);
		return select == nullptr ? std::string() : select->GetAttribute<Rml::String>("value", "");
	}

	Json ChordEditorPanel::events() const
	{
		return m_chords.value(m_scale ? "scales" : "events", Json::array());
	}

	int ChordEditorPanel::index() const
	{
		const Json events = this->events();
		for (size_t i = 0; i < events.size(); ++i)
			if (events[i].at("id") == m_event)
				return static_cast<int>(i);
		return -1;
	}

	std::string ChordEditorPanel::neighbor(int step) const
	{
		const Json events = m_chords.value("events", Json::array());
		const int selected = index();
		if (selected >= 0)
			for (int i = selected + step; i >= 0 && i < static_cast<int>(events.size()); i += step)
				if (const auto chord = events[static_cast<size_t>(i)].at("chord").get<std::string>();
					chord != g_undefined)
					return chord;
		return {};
	}

	void ChordEditorPanel::show()
	{
		if (!m_root)
			return;
		++m_asked; // what comes now replaces the answer to any question asked before
		const Json events = this->events();
		const int selected = index();
		const auto count = static_cast<int>(events.size());
		const Json event = selected < 0 ? Json::object() : events[static_cast<size_t>(selected)];
		// A scale event has no chord to add, type, play or find suggestions for.
		std::string chord = event.value("chord", std::string());
		if (m_scale && selected >= 0)
		{
			const engine::midi::Scale scale =
				engine::midi::parseScale(event.at("scale").get<std::string>()).value_or(engine::midi::Scale());
			chord = m_strings.text(chordassistant::noteNameId(scale.root)) + " " +
				chordassistant::scaleTitle(m_strings, scale.type);
		}
		const Json detected = event.value("detected", Json::array());
		if (Rml::Element* name = find("chord-editor-chord"); name != nullptr && name->GetInnerRML() != encode(chord))
			name->SetInnerRML(encode(chord));
		setFlag(find("chord-editor-previous"), "disabled", selected <= 0);
		setFlag(find("chord-editor-next"), "disabled", selected < 0 || selected + 1 == count);
		setFlag(find("chord-editor-add"), "disabled", m_scale || selected < 0 || selected + 1 != count); // p. 1321
		setFlag(find("chord-editor-detected"), "disabled", detected.empty()); // only events made from audio (p. 1327)
		// The Detected page of another event shows its Editor, and Detected again once an event has it.
		const std::string page = m_scale || (m_page == "detected" && detected.empty()) ? "editor" : m_page;
		for (const char* each : {"editor", "list", "proximity", "circle", "detected"})
			setFlag(find(std::string("chord-editor-") + each), "checked", page == each);
		const bool lists = page == "list" || (page == "detected" && m_highlight);
		const std::string algorithm = value("chord-editor-algorithm");
		const std::string before = neighbor(-1);
		const std::string after = neighbor(1);
		// Previous & Next Chord only for an unassigned chord between two assigned ones (p. 1324).
		const bool between = page == "list" && chord == g_undefined && !before.empty() && !after.empty();
		setClass(find("chord-editor-reference"), "hidden", !between);
		setClass(find("chord-editor-algorithm"), "hidden", !lists);
		setClass(find("chord-editor-cadenceType"), "hidden", !lists || algorithm != "cadence");
		setClass(find("chord-editor-commonNotes"), "hidden", !lists || algorithm != "commonNotes");
		setClass(find("chord-editor-mode"), "hidden", page != "circle");
		setClass(find("chord-editor-highlight"), "hidden", page != "detected");
		setFlag(find("chord-editor-highlight"), "checked", m_highlight);
		setClass(find("chord-editor-audio-event"), "hidden", page != "detected");
		setClass(find("chord-editor-midi"), "hidden", page != "editor" || m_scale);
		setFlag(find("chord-editor-midi"), "disabled", selected < 0);
		setClass(find("chord-editor-keyboard"), "hidden", page != "editor" || selected < 0);
		setClass(find(g_textField), "shown", page == "editor" && selected >= 0 && !m_scale);
		for (const char* each : {"add", "editor", "list", "proximity", "circle", "detected"})
			setClass(find(std::string("chord-editor-") + each), "hidden", m_scale);
		// What is typed stays until the event's chord or the event changes.
		if (const auto shown = std::make_pair(m_event, chord); shown != m_typed)
			if (auto* field = dynamic_cast<Rml::ElementFormControl*>(find(g_textField)))
			{
				m_typed = shown;
				field->SetValue(chord == g_undefined ? std::string() : chord);
				// After Tab the next event's chord is there to type over.
				if (auto* input = dynamic_cast<Rml::ElementFormControlInput*>(field);
					input != nullptr && input->IsPseudoClassSet("focus"))
					input->Select();
			}
		if (selected < 0)
		{
			setContent(hint(m_strings.text("chordEditor.selectEvent")));
			return;
		}
		if (m_scale)
		{
			showScale(event);
			return;
		}
		if (page == "editor")
		{
			setContent(chordassistant::editorRml(m_strings, engine::midi::parseChord(chord).value_or(ChordSymbol())));
			showKeyboard(event.at("pitches").get<std::vector<int>>());
			return;
		}
		if (page == "detected")
		{
			showAudioEvent();
			setContent(detectedRml(Json::array()));
			if (!m_highlight || before.empty())
				return;
		}
		if (page == "circle")
		{
			ask({{"kind", "circle"}, {"rootKey", m_origin}, {"minor", value("chord-editor-mode") == "minor"}}, page);
			return;
		}
		if (before.empty())
		{
			setContent(hint(m_strings.text("chordEditor.noChordBefore")));
			return;
		}
		Json parameters = {{"kind", page == "proximity" ? "proximity" : "list"}, {"chord", before}};
		if (lists)
			parameters["algorithm"] = algorithm;
		if (lists && algorithm == "cadence")
			parameters["cadenceType"] = value("chord-editor-cadenceType");
		if (lists && algorithm == "commonNotes")
			parameters["commonNotes"] = find("chord-editor-commonNotes")->GetAttribute<int>("value", 2);
		if (between && value("chord-editor-reference") == "both")
			parameters["next"] = after;
		ask(std::move(parameters), page);
	}

	void ChordEditorPanel::ask(Json parameters, const std::string& page)
	{
		const std::string reference = parameters.value("chord", std::string());
		parameters["progressions"] = true;
		m_binding.send("chordPads.assistant", std::move(parameters),
			[this, asked = m_asked, page, reference, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok() || m_asked != asked)
					return;
				setContent(page == "detected" ? detectedRml(result.value.at("suggestions"))
											  : chordassistant::pageRml(m_strings, page, result.value, reference));
			});
	}

	// The chords detected in the audio, the most likely first (p. 1328), those among the suggestions with their level.
	std::string ChordEditorPanel::detectedRml(const Json& suggestions) const
	{
		const Json events = m_chords.value("events", Json::array());
		const int selected = index();
		std::string rml;
		if (selected >= 0)
			for (const Json& chord : events[static_cast<size_t>(selected)].at("detected"))
			{
				const auto found = std::find_if(suggestions.begin(), suggestions.end(),
					[&chord](const Json& suggestion) { return suggestion.at("chord") == chord; });
				rml += found == suggestions.end()
					? chordassistant::suggestionRml(m_strings, {{"chord", chord}}, {})
					: chordassistant::suggestionRml(m_strings, *found, chordassistant::levelClass(*found));
			}
		return rml;
	}

	// The name of the audio event that the selected chord event was made from (p. 1328).
	void ChordEditorPanel::showAudioEvent()
	{
		const Json events = m_chords.value("events", Json::array());
		const auto audio = events.at(static_cast<size_t>(index())).at("audioEvent").get<uint64_t>();
		m_binding.send("event.get", {{"events", {audio}}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				Rml::Element* shown = alive.expired() ? nullptr : find("chord-editor-audio-event");
				if (shown == nullptr)
					return;
				const Json found = result.ok() ? result.value.at("events") : Json::array();
				const std::string name = found.empty() ? "" : found.front().at("name").get<std::string>();
				if (shown->GetInnerRML() != encode(name))
					shown->SetInnerRML(encode(name));
			});
	}

	void ChordEditorPanel::setContent(const std::string& rml)
	{
		Rml::Element* content = find("chord-editor-content");
		if (content == nullptr)
			return;
		// The same content keeps its elements, so that a click still ends on the one it pressed.
		if (m_content != rml)
		{
			m_content = rml;
			content->SetInnerRML(rml);
		}
		chordassistant::showRecent(*content, m_recent);
		if (Rml::Context* context = content->GetContext())
			context->RequestNextUpdate(0);
	}

	void ChordEditorPanel::showScale(const Json& event)
	{
		const engine::midi::Scale scale =
			engine::midi::parseScale(event.at("scale").get<std::string>()).value_or(engine::midi::Scale());
		std::string rml = R"(<div class="chord-editor-row">)";
		for (int key = 0; key < 12; ++key)
			rml += editorButton(
				"root", std::to_string(key), m_strings.text(chordassistant::noteNameId(key)), key == scale.root);
		rml += R"(</div><div class="chord-editor-row">)";
		// The scales in use (Musical Scale Setup, p. 1332) and the event's own.
		const std::string own = engine::midi::scaleTypeName(scale.type);
		std::vector<std::string> names = engine::midi::usedScaleNames();
		if (std::find(names.begin(), names.end(), own) == names.end())
			names.push_back(own);
		for (const std::string& name : names)
		{
			const auto type = engine::midi::scaleTypeFromName(name).value_or(scale.type);
			rml += std::string("<button ") + (chordassistant::userNamed(type) ? R"(data-i18n-user="" )" : "") +
				R"(class="chord-editor-scale" part="scale" value=")" + encode(name) + '"' +
				(name == own ? R"( checked="")" : "") + ">" + encode(chordassistant::scaleTitle(m_strings, type)) +
				"</button>";
		}
		setContent(rml + "</div>");
		std::vector<int> pitches;
		const std::vector<int> steps = engine::midi::scaleSteps(scale.type);
		for (int pitch = 24; pitch <= 96; ++pitch)
			if (std::find(steps.begin(), steps.end(), (pitch - scale.root + 12) % 12) != steps.end())
				pitches.push_back(pitch);
		showKeyboard(pitches);
	}

	void ChordEditorPanel::showKeyboard(const std::vector<int>& pitches)
	{
		Rml::Element* keys = find("chord-editor-keyboard");
		if (keys == nullptr)
			return;
		// C0 to C6, and as many octaves more as the voicing needs.
		int low = 24;
		int high = 96;
		for (const int pitch : pitches)
		{
			low = std::min(low, pitch / 12 * 12);
			high = std::max(high, std::min((pitch + 11) / 12 * 12, 127));
		}
		const int count = high - low + 1;
		if (keys->GetNumChildren() != count || keys->GetChild(0)->GetAttribute<int>("pitch", -1) != low)
			keys->SetInnerRML(chordassistant::keysRml(low, count));
		for (int i = 0; i < keys->GetNumChildren(); ++i)
			setClass(keys->GetChild(i), "played", std::find(pitches.begin(), pitches.end(), low + i) != pitches.end());
	}

	void ChordEditorPanel::assignTyped(bool next)
	{
		GlobalEventLane* lane = m_lane ? m_lane() : nullptr;
		const auto* field = dynamic_cast<const Rml::ElementFormControl*>(find(g_textField));
		const int selected = index();
		if (lane == nullptr || field == nullptr || selected < 0)
			return;
		const Json events = m_chords.at("events");
		const Json& event = events[static_cast<size_t>(selected)];
		const std::string typed = field->GetValue();
		const auto chord = engine::midi::parseChord(typed);
		if (!chord || engine::midi::chordName(*chord) != event.at("chord"))
			lane->define(m_event, typed); // which also says why it can't, if it isn't a chord
		if (!next || !chord)
			return;
		if (static_cast<size_t>(selected) + 1 < events.size())
			lane->select(events[static_cast<size_t>(selected) + 1].at("id").get<uint64_t>());
		else
			lane->addNext();
	}

	void ChordEditorPanel::assign(const std::string& text)
	{
		m_binding.send("chord.set", {{"events", {{{"event", m_event}, {m_scale ? "scale" : "chord", text}}}}});
		// As the lane auditions a pressed event (p. 1329), which has the chord by then: with its own voicing.
		if (m_chords.value("acousticFeedback", false) && m_chords.value("audition", uint64_t{0}) != 0 &&
			!m_chords.value("mute", false))
		{
			m_binding.send("chord.audition", {{"event", m_event}});
			m_auditioning = true;
		}
	}

	void ChordEditorPanel::press(const Rml::Element& target, int button)
	{
		const int selected = index();
		if (selected < 0)
			return;
		if (m_scale)
		{
			if (button == 0)
				pressScale(target);
			return;
		}
		if (const Rml::Element* part = withAttribute(&target, "part"); part != nullptr && button == 0)
		{
			const Json events = m_chords.at("events");
			const auto name = events[static_cast<size_t>(selected)].at("chord").get<std::string>();
			const ChordSymbol chord =
				chordassistant::pressed(engine::midi::parseChord(name).value_or(ChordSymbol()), *part);
			if (chord.root >= 0) // a root first
				assign(engine::midi::chordName(chord));
			return;
		}
		const Rml::Element* suggestion = withAttribute(&target, "chord");
		if (suggestion == nullptr)
			return;
		const auto chord = suggestion->GetAttribute<Rml::String>("chord", "");
		if (button == 0)
		{
			chordassistant::clicked(m_recent, chord);
			assign(chord);
			if (Rml::Element* content = find("chord-editor-content"))
				chordassistant::showRecent(*content, m_recent);
		}
		else if (button == 1 && m_page == "circle")
		{
			// Use as Origin (p. 1327): the chord is the tonic of a major or minor key.
			const ChordSymbol tonic = engine::midi::parseChord(chord).value_or(ChordSymbol());
			m_origin = std::max(tonic.root, 0);
			if (Rml::Element* mode = find("chord-editor-mode"))
				widgets::fill(*mode, chordassistant::modes(m_strings), tonic.type == "min" ? "minor" : "major");
			show();
		}
	}

	// A root note, from its button or a key of the keyboard, or a scale (p. 1331).
	void ChordEditorPanel::pressScale(const Rml::Element& target)
	{
		const Rml::Element* part = withAttribute(&target, "part");
		const Rml::Element* key = withAttribute(&target, "pitch");
		const std::string before = events()[static_cast<size_t>(index())].at("scale").get<std::string>();
		engine::midi::Scale scale = engine::midi::parseScale(before).value_or(engine::midi::Scale());
		if (part != nullptr && part->GetAttribute<Rml::String>("part", "") == "scale")
			scale.type =
				engine::midi::scaleTypeFromName(part->GetAttribute<Rml::String>("value", "")).value_or(scale.type);
		else if (part != nullptr)
			scale.root = part->GetAttribute<int>("value", scale.root);
		else if (key != nullptr)
			scale.root = key->GetAttribute<int>("pitch", scale.root) % 12;
		else
			return;
		assign(engine::midi::scaleName(scale));
	}

	void ChordEditorPanel::ProcessEvent(Rml::Event& event)
	{
		const Rml::Element* target = event.GetTargetElement();
		if (event == Rml::EventId::Mouseup)
		{
			if (std::exchange(m_auditioning, false))
				m_binding.send("chord.audition", {{"on", false}});
			return;
		}
		if (target == nullptr)
			return;
		if (event == Rml::EventId::Mousedown)
		{
			press(*target, event.GetParameter<int>("button", 0));
		}
		else if (event == Rml::EventId::Keydown)
		{
			if (target->GetId() != g_textField ||
				event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN) != Rml::Input::KI_TAB ||
				event.GetParameter<bool>("shift_key", false))
				return;
			event.StopPropagation(); // the document's Tab moves the focus
			assignTyped(true);
		}
		else if (target->GetId() == g_textField)
		{
			if (event == Rml::EventId::Change && event.GetParameter<bool>("linebreak", false))
				assignTyped(false);
		}
		else if (event == Rml::EventId::Change)
		{
			show(); // one of the lists chose something else
		}
		else if (const Rml::Element* page = withAttribute(target, "page"))
		{
			m_page = page->GetAttribute<Rml::String>("page", "editor");
			show();
		}
		else if (const Rml::Element* setting = withAttribute(target, "setting"))
		{
			if (setting->GetAttribute<Rml::String>("setting", "") == "midi")
			{
				listen(!m_listening);
				return;
			}
			m_highlight = !m_highlight;
			show();
		}
		else
		{
			const Rml::Element* actor = withAttribute(target, "action");
			const std::function<GlobalEventLane*()>& laneOf = m_scale ? m_scaleLane : m_lane;
			GlobalEventLane* lane = laneOf ? laneOf() : nullptr;
			if (actor == nullptr || lane == nullptr)
				return;
			const auto action = actor->GetAttribute<Rml::String>("action", "");
			const Json events = this->events();
			const int to = index() + (action == "previous" ? -1 : 1);
			if (action == "add")
				lane->addNext();
			else if (index() >= 0 && to >= 0 && to < static_cast<int>(events.size()))
				lane->select(events[static_cast<size_t>(to)].at("id").get<uint64_t>());
		}
	}
}
