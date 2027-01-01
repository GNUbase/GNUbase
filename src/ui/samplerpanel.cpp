// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/samplerpanel.h"

#include "platform/log.h"
#include "ui/canvas.h"
#include "ui/localization.h"
#include "ui/rmlui.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Property.h>
#include <RmlUi/Core/StringUtilities.h>
#include <RmlUi/Core/SystemInterface.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <exception>
#include <initializer_list>
#include <sstream>
#include <utility>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		// The markers and the handles are drag elements: their drag events come wherever the mouse is, and the
		// dragend wherever the button goes up, outside the window too.
		constexpr std::array<Rml::EventId, 8> g_events = {Rml::EventId::Dragstart, Rml::EventId::Drag,
			Rml::EventId::Dragend, Rml::EventId::Click, Rml::EventId::Dblclick, Rml::EventId::Change,
			Rml::EventId::Mousedown, Rml::EventId::Keydown};

		constexpr int64_t g_maxPixels = 65536;  // media.peaks' limits
		constexpr double g_dragThreshold = 3.0; // dp the mouse moves before a press in the display selects a range
		constexpr int64_t g_maxColumnValues = 262144;
		// Manual slicing's markers (p. 720), as many as one less than the sampler's slices, which the display shows.
		constexpr int g_maxSliceMarkers = 127;

		// The sections and the parameters they show, by processor.list's names (reference manual pp. 718-722, 730).
		struct Section
		{
			const char* id;
			const char* titleId;
			std::vector<const char*> parameters;
		};

		const std::vector<Section>& sections()
		{
			static const std::vector<Section> list = {
				{"playback", "sampler.sectionPlayback",
					{"Playback mode", "Quality", "Turntable", "Warp", "Warp mode", "Sync", "Original tempo", "Speed",
						"Formant", "Loop mode", "Start", "End", "Loop start", "Loop end", "Loop crossfade", "Fade in",
						"Fade out"}},
				{"voices", "",
					{"Reverse", "One shot", "Monophonic", "Legato", "Slice mode", "Slices", "Sample tempo", "Grid",
						"Slice threshold", "Slice min length", "Slice grid catch", "Slice fade in", "Slice fade out",
						"Sample gain"}},
				{"pitch", "sampler.sectionPitch",
					{"Fixed pitch", "Octave", "Coarse", "Fine", "Glide", "Fingered", "Pitch envelope amount",
						"Pitch envelope mode", "Pitch envelope velocity", "Pitch LFO", "Pitch LFO depth"}},
				{"filter", "sampler.sectionFilter",
					{"Filter", "Filter type", "Cutoff", "Resonance", "Drive", "Cutoff key follow",
						"Filter envelope amount", "Filter envelope mode", "Filter envelope velocity", "Filter LFO",
						"Filter LFO depth"}},
				{"amp", "sampler.sectionAmp",
					{"Volume", "Pan", "Attack", "Decay", "Sustain", "Release", "Amp envelope mode",
						"Amp envelope velocity", "Volume LFO", "Volume LFO depth", "Pan LFO", "Pan LFO depth"}},
				{"lfo", "sampler.sectionLfo",
					{"LFO 1 waveform", "LFO 1 shape", "LFO 1 frequency", "LFO 1 sync", "LFO 1 note", "LFO 1 phase",
						"LFO 1 random phase", "LFO 1 retrigger", "LFO 1 modulation wheel", "LFO 2 waveform",
						"LFO 2 shape", "LFO 2 frequency", "LFO 2 sync", "LFO 2 note", "LFO 2 phase",
						"LFO 2 random phase", "LFO 2 retrigger", "LFO 2 modulation wheel"}},
				{"keyboard", "sampler.sectionKeyboard", {"Pitchbend", "Root key", "Key low", "Key high"}},
			};
			return list;
		}

		// The markers of the waveform display and the parameters they set (p. 717): the fades' and the loop
		// crossfade's mark the lengths' ends, from Start, End and the loop's end.
		constexpr std::array<const char*, 7> g_markers = {
			"Start", "End", "Loop start", "Loop end", "Fade in", "Fade out", "Loop crossfade"};

		const char* markerTitleId(const std::string& marker)
		{
			static const std::array<std::pair<const char*, const char*>, 7> titles = {{{"Start", "sampler.markerStart"},
				{"End", "sampler.markerEnd"}, {"Loop start", "sampler.markerLoopStart"},
				{"Loop end", "sampler.markerLoopEnd"}, {"Fade in", "sampler.markerFadeIn"},
				{"Fade out", "sampler.markerFadeOut"}, {"Loop crossfade", "sampler.markerLoopCrossfade"}}};
			for (const auto& [name, id] : titles)
				if (marker == name)
					return id;
			return "";
		}

		std::string markerTitle(const StringTable& strings, const std::string& marker)
		{
			const char* id = markerTitleId(marker);
			return *id != '\0' ? strings.text(id) : marker;
		}

		bool isLength(const std::string& marker)
		{
			return marker == "Fade in" || marker == "Fade out" || marker == "Loop crossfade";
		}

		// The bars between two markers that a drag moves together, keeping their distance (p. 717).
		struct Bar
		{
			const char* id;
			const char* from;
			const char* to;
		};
		constexpr std::array<Bar, 2> g_bars = {Bar{"range", "Start", "End"}, Bar{"loop", "Loop start", "Loop end"}};

		const Bar* barOf(const std::string& id)
		{
			for (const Bar& bar : g_bars)
				if (id == bar.id)
					return &bar;
			return nullptr;
		}

		// The keyboard's handles and the parameters they set (p. 730).
		struct Handle
		{
			const char* id;
			const char* parameter;
			const char* titleId;
		};
		constexpr std::array<Handle, 3> g_handles = {Handle{"low", "Key low", "sampler.keyLow"},
			Handle{"high", "Key high", "sampler.keyHigh"}, Handle{"root", "Root key", "sampler.rootKey"}};

		const Handle* handleOf(const std::string& id)
		{
			for (const Handle& handle : g_handles)
				if (id == handle.id)
					return &handle;
			return nullptr;
		}

		constexpr int g_keys = 128;

		// How many of the history's last steps are the sampler panel's own (p. 730), as sampler.undo keeps to.
		constexpr size_t g_historySteps = 20;

		// How long the event received indicator stays lit after the last note-on or controller (p. 713).
		constexpr double g_receivedSeconds = 0.25;

		// The markers whose positions Snap to Zero Crossing moves to where the sample crosses zero (p. 713).
		bool snapsToZero(const std::string& marker)
		{
			return marker == "Start" || marker == "End" || marker == "Loop start" || marker == "Loop end";
		}

		double now()
		{
			Rml::SystemInterface* system = Rml::GetSystemInterface();
			return system != nullptr ? system->GetElapsedTime() : 0.0;
		}

		std::string encode(const std::string& text)
		{
			return Rml::StringUtilities::EncodeRml(text);
		}

		void setClass(Rml::Element* element, const char* name, bool set)
		{
			if (element != nullptr && element->IsClassSet(name) != set)
				element->SetClass(name, set);
		}

		void setText(Rml::Element* element, const std::string& text)
		{
			const std::string rml = encode(text);
			if (element != nullptr && element->GetInnerRML() != rml)
				element->SetInnerRML(rml);
		}

		void setChecked(Rml::Element* element, bool set)
		{
			if (element == nullptr || element->HasAttribute("checked") == set)
				return;
			if (set)
				element->SetAttribute("checked", "");
			else
				element->RemoveAttribute("checked");
		}

		Rml::Property percent(double value)
		{
			return {static_cast<float>(value * 100.0), Rml::Unit::PERCENT};
		}

		// The element or its nearest ancestor with the attribute.
		Rml::Element* withAttribute(Rml::Element* element, const char* name)
		{
			for (; element != nullptr; element = element->GetParentNode())
				if (element->HasAttribute(name))
					return element;
			return nullptr;
		}

		// The element or its nearest ancestor with one of the ids, e.g. a button when the click was on its icon.
		const Rml::Element* withId(const Rml::Element* element, std::initializer_list<const char*> ids)
		{
			for (; element != nullptr; element = element->GetParentNode())
				for (const char* id : ids)
					if (element->GetId() == id)
						return element;
			return nullptr;
		}

		// The element is the ancestor or lies in it.
		bool within(const Rml::Element* element, const Rml::Element* ancestor)
		{
			for (; ancestor != nullptr && element != nullptr; element = element->GetParentNode())
				if (element == ancestor)
					return true;
			return false;
		}

		const Json* findIn(const Json& project, const char* list, const Json& id)
		{
			const auto items = project.find(list);
			if (items == project.end() || !id.is_number_unsigned() || id.get<uint64_t>() == 0)
				return nullptr;
			for (const Json& item : *items)
				if (item.at("id") == id)
					return &item;
			return nullptr;
		}

		bool isBlack(int key)
		{
			const int note = key % 12;
			return note == 1 || note == 3 || note == 6 || note == 8 || note == 10;
		}
	}

	SamplerPanel::SamplerPanel(EngineBinding& binding, const StringTable& strings, Rml::Element& element,
		std::function<void(uint64_t track, bool keepSettings)> importSample)
		: m_binding(binding), m_strings(strings), m_importSample(std::move(importSample)),
		  m_stepOwner(binding.stepOwner("sampler")), m_root(element.GetObserverPtr())
	{
		const auto title = [this](const char* id) { return encode(m_strings.text(id)); };
		std::string keys;
		for (int key = 0; key < g_keys; ++key)
			keys += R"(<div class="sampler-key)" + std::string(isBlack(key) ? " black" : "") + R"(" key=")" +
				std::to_string(key) + R"("/>)";
		std::string handles;
		for (const Handle& handle : g_handles)
			handles += std::string(R"(<div class="sampler-handle)") +
				(std::string(handle.id) == "root" ? " root" : "") + R"(" handle=")" + handle.id + R"(" title=")" +
				encode(m_strings.text(handle.titleId)) + R"("/>)";
		std::string markers;
		for (const Bar& bar : g_bars)
			markers += std::string(R"(<div class="sampler-bar)") + (std::string(bar.id) == "loop" ? " loop" : "") +
				R"(" bar=")" + bar.id + R"(" title=")" +
				encode(m_strings.text("sampler.moveMarkers",
					{{"first", markerTitle(m_strings, bar.from)}, {"second", markerTitle(m_strings, bar.to)}})) +
				R"("/>)";
		for (const char* marker : g_markers)
			markers += std::string(R"(<div class="sampler-marker)") +
				(std::string(marker).rfind("Loop", 0) == 0 ? " loop" : "") + (isLength(marker) ? " length" : "") +
				R"(" marker=")" + marker + R"(" title=")" + encode(markerTitle(m_strings, marker)) +
				R"("><div class="sampler-marker-line"/><div class="sampler-marker-flag"/></div>)";
		std::string slices;
		for (int index = 0; index < g_maxSliceMarkers; ++index)
			slices += std::string(R"(<div class="sampler-slice off" slice=")") + std::to_string(index) +
				R"(" title=")" + title("sampler.sliceMarker") + R"("><div class="sampler-slice-line"/></div>)";
		// The envelope editors (pp. 722-727), one graph each that the section headers' toggles show, with the nodes
		// added as the envelope has them (showEnvelopes).
		std::string menuId = "sampler-envelope-menu-" + m_stepOwner;
		std::replace(menuId.begin(), menuId.end(), ' ', '-');
		std::string envelopes;
		for (int envelope = 0; envelope < 3; ++envelope)
		{
			const std::string name =
				std::array<const char*, 3>{"pitch", "filter", "amp"}.at(static_cast<size_t>(envelope));
			envelopes.append(R"(<div class="sampler-envelope off" id="sampler-envelope-)").append(name).append(R"(">)");
			// The focused node's Time and Level and Fixed Mode (pp. 724-725).
			envelopes.append(R"(<div class="sampler-envelope-bar"><span class="sampler-label">)");
			envelopes.append(encode(m_strings.text("sampler.time"))).append("</span>");
			envelopes.append(R"(<valuefield class="sampler-node-field" title=")").append(title("sampler.time"));
			envelopes.append(R"(" min="0" max="100" default="0" value="0" decimals="3" unit="s" )");
			envelopes.append(R"(id="sampler-envelope-time-)")
				.append(name)
				.append(R"(" envelope-field="time" envelope=")");
			envelopes.append(std::to_string(envelope)).append(R"("/><span class="sampler-label">)");
			envelopes.append(encode(m_strings.text("sampler.level"))).append("</span>");
			envelopes.append(R"(<valuefield class="sampler-node-field" title=")").append(title("sampler.level"));
			envelopes.append(R"(" min="0" max="100" default="0" value="0" decimals="1" unit="%" )");
			envelopes.append(R"(id="sampler-envelope-level-)")
				.append(name)
				.append(R"(" envelope-field="level" envelope=")");
			envelopes.append(std::to_string(envelope)).append(R"("/><button type="toggle" title=")");
			envelopes.append(title("sampler.fixedMode")).append(R"(" id="sampler-envelope-fixed-)");
			envelopes.append(name).append(R"(" envelope=")").append(std::to_string(envelope)).append(R"(">)");
			envelopes.append(encode(m_strings.text("sampler.fixed"))).append("</button></div>)");
			envelopes.append(R"(<div class="sampler-envelope-graph" id="sampler-envelope-graph-)").append(name);
			envelopes.append(R"(" envelope-graph=")").append(std::to_string(envelope));
			envelopes.append(R"(" contextmenu=")").append(menuId);
			envelopes.append(R"("><div class="sampler-envelope-plot" id="sampler-envelope-plot-)").append(name);
			envelopes.append(R"("><div class="sampler-node-rect off"/></div></div></div>)");
		}
		element.SetInnerRML(R"(<div class="sampler-panel empty" id="sampler-panel" focuszone="sampler">)"
							R"(<div class="sampler-hint">)" +
			encode(m_strings.text("sampler.empty")) +
			R"(</div>)"
			R"(<div class="sampler-toolbar">)"
			// The panel's own edit history (p. 730): the sampler's last steps, enabled as the history says.
			R"(<button id="sampler-undo" class="icon-only" title=")" +
			title("sampler.undoTip") +
			R"(" disabled="">)"
			R"(<svg class="icon" src="../icons/general-undo.svg"/></button>)"
			R"(<button id="sampler-redo" class="icon-only" title=")" +
			title("sampler.redoTip") +
			R"(" disabled="">)"
			R"(<svg class="icon" src="../icons/general-redo.svg"/></button>)"
			R"(<button id="sampler-read" type="toggle" title=")" +
			title("sampler.readTip") + R"(" disabled="">)" + encode(m_strings.text("sampler.read")) + "</button>" +
			R"(<button id="sampler-ab" type="toggle" title=")" + title("sampler.abTip") + R"(">)" +
			encode(m_strings.text("sampler.settingsA")) + "</button>" +
			R"(<span id="sampler-received" class="event-indicator" title=")" + title("sampler.receivedTip") + R"("/>)" +
			R"(<button id="sampler-zero" type="toggle" title=")" + title("sampler.zeroTip") + R"(">)" +
			encode(m_strings.text("sampler.zero")) + "</button>" + R"(<button id="sampler-import" title=")" +
			title("sampler.importTip") + R"(">)" + encode(m_strings.text("sampler.import")) +
			"</button>"
			R"(<span id="sampler-file" class="sampler-file" data-i18n-user=""/>)"
			R"(<span id="sampler-message" class="sampler-message"/>)"
			R"(<valuefield id="sampler-level" class="sampler-level" title=")" +
			title("sampler.levelTip") +
			R"(" min="-96" max="0" default="0" value="0" decimals="1" unit="dB"/>)"
			R"(<button id="sampler-normalize" title=")" +
			title("sampler.normalizeTip") + R"(">)" + encode(m_strings.text("sampler.normalize")) + "</button>" +
			R"(<button id="sampler-trim" title=")" + title("sampler.trimTip") + R"(">)" +
			encode(m_strings.text("sampler.trim")) + "</button>" + R"(<button id="sampler-full" title=")" +
			title("sampler.fullTip") + R"(">)" + encode(m_strings.text("sampler.full")) + "</button>" +
			R"(<button id="sampler-phrase" class="sampler-phrase" title=")" + title("sampler.phraseTip") + R"(">)" +
			encode(m_strings.text("sampler.phrase")) + "</button>" +
			R"(<button id="sampler-lock" type="toggle" title=")" + title("sampler.lockTip") + R"(">)" +
			encode(m_strings.text("sampler.lock")) + "</button>" + R"(<button id="sampler-midi-reset" title=")" +
			title("sampler.midiResetTip") + R"(">)" + encode(m_strings.text("sampler.reset")) +
			"</button>"
			R"(</div><div class="sampler-timeline"><ruler class="sampler-ruler"/>)"
			R"(<select id="sampler-ruler-format" class="sampler-ruler-format" title=")" +
			title("sampler.rulerFormat") +
			R"("/></div>)"
			R"(<div class="sampler-view"><div class="sampler-display" id="sampler-display"><waveform class="sampler-wave"/>)"
			R"(<div class="sampler-outside sampler-before"/><div class="sampler-outside sampler-after"/>)"
			R"(<div class="sampler-loop"/><div class="sampler-selection off"/>)" +
			slices + markers +
			R"(</div><fader id="sampler-vertical-zoom" min="-6" max="0" default="0" step="0.1" title=")" +
			title("sampler.verticalZoom") +
			R"("/>)"
			R"(</div><div class="sampler-zoom"><slider id="sampler-scroll" min="0" max="1" default="0" step="0.01"/>)"
			R"(<slider id="sampler-horizontal-zoom" min="0" max="1" default="0" step="0.01" title=")" +
			title("sampler.horizontalZoom") +
			R"("/>)"
			R"(</div><div class="sampler-envelopes" id="sampler-envelopes">)" +
			envelopes + R"(</div><div class="sampler-handles" id="sampler-handles">)" + handles +
			R"(</div><div class="sampler-keyboard" id="sampler-keyboard">)" + keys +
			R"(</div><div class="sampler-sections" id="sampler-sections"/></div>)");
		// The value fields that show a number with a unit are user data; their tooltips stay audited.
		Rml::ElementList fields;
		element.QuerySelectorAll(fields, ".sampler-node-field .valuefield-text");
		element.QuerySelectorAll(fields, ".sampler-level .valuefield-text");
		for (Rml::Element* field : fields)
			field->SetAttribute("data-i18n-user", "");
		for (const Rml::EventId id : g_events)
			element.AddEventListener(id, this);
		element.AddEventListener(m_dropEvent, this);
		// What a right click in an envelope's graph opens (p. 725), in the document, where the popup behavior finds it.
		if (Rml::ElementDocument* document = element.GetOwnerDocument())
		{
			const Rml::ElementPtr holder = document->CreateElement("div");
			holder->SetInnerRML(R"(<menu class="sampler-envelope-menu" id=")" + menuId + R"(">)" +
				std::string(R"(<menuitem sampler-action="copy">)") + encode(m_strings.text("sampler.menuCopy")) +
				R"(</menuitem><menuitem sampler-action="paste">)" + encode(m_strings.text("sampler.menuPaste")) +
				R"(</menuitem><menuitem sampler-action="replace">)" + encode(m_strings.text("sampler.menuReplace")) +
				R"(</menuitem><menuitem sampler-action="duplicate">)" +
				encode(m_strings.text("sampler.menuDuplicate")) + R"(</menuitem><menuitem sampler-action="invert">)" +
				encode(m_strings.text("sampler.menuInvertLevels")) +
				R"(</menuitem><menuitem sampler-action="reverse">)" +
				encode(m_strings.text("sampler.menuReverseTimes")) +
				R"(</menuitem><menuitem sampler-action="sustain">)" +
				encode(m_strings.text("sampler.menuSetSustainNode")) + "</menuitem></menu>");
			Rml::Element* menu = document->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
			menu->AddEventListener(Rml::EventId::Click, this);
			m_envelopeMenu = menu->GetObserverPtr();
		}
		m_subscriptions.push_back(m_binding.on("automation.values",
			[this](const engine::Event&)
			{
				if (!m_channel.is_object() ||
					m_binding.moved(m_channel.at("id").get<uint64_t>()).count("instrumentParameters") == 0)
					return;
				readValues();
				show();
			}));
		for (const char* name : {"media.peaksProgress", "media.peaksReady"})
			m_subscriptions.push_back(m_binding.on(name,
				[this](const engine::Event& event)
				{
					if (m_media != 0 && event.data.value("media", Json()) == m_media)
					{
						m_asked = {};
						ask();
					}
				}));
		// Lock Parameter Settings and the Normalization Level are a user setting, so they outlast the panel.
		m_subscriptions.push_back(m_binding.on("settings.changed",
			[this](const engine::Event& event)
			{
				const Json& values = event.data.at("values");
				// The panel's own changes on their way, e.g. a drag of the level, aren't set back by older ones
				// (#1180).
				if (const auto settings = values.find("ui.samplerPanel"); settings != values.end() && m_savesSent == 0)
				{
					m_settingsKnown = true;
					applySettings(*settings);
				}
			}));
		// The event received indicator lights up at note-ons and controllers from the track's MIDI input (p. 713).
		m_subscriptions.push_back(
			m_binding.on("midi.activity", [this](const engine::Event& event) { received(event.data); }));
		m_subscriptions.push_back(
			m_binding.on("midi.changed", [this](const engine::Event& event) { readPorts(event.data); }));
		// Undo and Redo are enabled while the step next to the history's position is one the sampler's (p. 730).
		for (const char* name : {"history.changed", "project.reset"})
			m_subscriptions.push_back(m_binding.on(name, [this](const engine::Event&) { requestHistory(); }));
		requestHistory();
		m_binding.send("settings.get", {{"key", "ui.samplerPanel"}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok() && !m_settingsKnown)
					applySettings(result.value.at("value"));
			});
		m_binding.send("processor.list", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					build(result.value);
			});
	}

	void SamplerPanel::requestHistory()
	{
		m_binding.send("history.get", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_historySteps = result.value.at("steps");
				m_historyPosition = result.value.at("position").get<size_t>();
				showHistory();
			});
	}

	// Undo and Redo are enabled while the step next to the history's position changed the shown track's sampler and
	// is among the last ones (p. 730), as sampler.undo and sampler.redo have it.
	void SamplerPanel::showHistory()
	{
		const auto mine = [&](size_t index)
		{
			return m_track != 0 && m_historySteps.at(index).at("samplerTrack").get<uint64_t>() == m_track &&
				index + g_historySteps >= m_historySteps.size();
		};
		const auto enable = [this](const char* id, bool enabled)
		{
			Rml::Element* button = find(id);
			if (button == nullptr || button->HasAttribute("disabled") != enabled)
				return;
			if (enabled)
				button->RemoveAttribute("disabled");
			else
				button->SetAttribute("disabled", "");
		};
		enable("sampler-undo", m_historyPosition > 0 && mine(m_historyPosition - 1));
		enable("sampler-redo", m_historyPosition < m_historySteps.size() && mine(m_historyPosition));
	}

	SamplerPanel::~SamplerPanel()
	{
		// The indicator stops listening with the panel. Sending may throw, which a destructor must not pass on.
		try
		{
			listen(false);
		}
		catch (const std::exception& error)
		{
			logging::warning("The sampler panel cannot stop listening for MIDI input: {}", error.what());
		}
		if (Rml::Element* root = m_root.get())
		{
			for (const Rml::EventId id : g_events)
				root->RemoveEventListener(id, this);
			root->RemoveEventListener(m_dropEvent, this);
		}
		if (Rml::Element* menu = m_envelopeMenu.get())
		{
			menu->RemoveEventListener(Rml::EventId::Click, this);
			if (Rml::Element* parent = menu->GetParentNode())
				parent->RemoveChild(menu);
		}
	}

	Rml::Element* SamplerPanel::find(const std::string& id) const
	{
		Rml::Element* root = m_root.get();
		return root == nullptr ? nullptr : root->QuerySelector("#" + id);
	}

	// The sections' controls, from the sampler's parameters: a toggle for those that are on or off, a drop-down list
	// for those with options, a value field for the others.
	void SamplerPanel::build(const Json& processors)
	{
		for (const Json& processor : processors.at("processors"))
		{
			if (processor.at("id") != "sampler")
				continue;
			for (const Json& item : processor.at("parameters"))
				m_parameters.push_back({item.at("id").get<uint32_t>(), item.at("name").get<std::string>(),
					item.at("minimum").get<double>(), item.at("maximum").get<double>(),
					item.at("default").get<double>(), item.value("unit", std::string()), item.value("stepped", false),
					item.value("options", std::vector<std::string>()), {}});
		}
		Rml::Element* list = find("sampler-sections");
		if (list == nullptr)
			return;
		std::string rml;
		for (const Section& section : sections())
		{
			const std::string sectionTitle = section.titleId != nullptr && *section.titleId != '\0'
				? m_strings.text(section.titleId)
				: std::string();
			rml += std::string(R"(<div class="sampler-section" section=")") + section.id +
				R"("><div class="sampler-section-title"><span>)" + encode(sectionTitle) + "</span>";
			// The pitch, filter and amp envelopes' editors are shown from their sections' headers (p. 722).
			if (const std::string id = section.id; id == "pitch" || id == "filter" || id == "amp")
				rml += R"(<button id="sampler-envelope-toggle-)" + id + R"(" type="toggle" title=")" +
					encode(m_strings.text("sampler.toggleModulators", {{"name", sectionTitle}})) + R"(">)" +
					encode(m_strings.text("sampler.mod")) + "</button>";
			rml += "</div>";
			for (const char* name : section.parameters)
			{
				const Parameter* found = parameter(name);
				if (found == nullptr)
					continue;
				const std::string id = std::to_string(found->id);
				std::string attributes = R"( data-i18n-user="" id="sampler-parameter-)";
				attributes.append(id).append(R"(" parameter=")").append(id);
				attributes.append(R"(" title=")").append(encode(found->name)).append("\"");
				const std::string label =
					R"(<span class="sampler-label" data-i18n-user="">)" + encode(found->name) + "</span>";
				rml += R"(<div class="sampler-control">)";
				if (found->options == std::vector<std::string>{"Off", "On"})
				{
					rml.append(R"(<button type="toggle")").append(attributes).append(">");
					rml.append(encode(found->name)).append("</button>");
				}
				else if (!found->options.empty())
				{
					rml.append(label).append("<select").append(attributes).append("/>");
				}
				else
				{
					// Whole numbers step by one; shares of the sample show three decimals.
					std::string decimals = found->maximum <= 1.0 ? "3" : "1";
					if (found->stepped)
						decimals = R"(0" step="1)";
					rml.append(label).append("<valuefield").append(attributes);
					rml.append(R"( min=")").append(widgets::format(static_cast<float>(found->minimum)));
					rml.append(R"(" max=")").append(widgets::format(static_cast<float>(found->maximum)));
					rml.append(R"(" default=")").append(widgets::format(static_cast<float>(found->defaultValue)));
					rml.append(R"(" decimals=")").append(decimals);
					rml.append(R"(" unit=")").append(encode(found->unit)).append(R"("/>)");
				}
				rml += "</div>";
			}
			rml += "</div>";
		}
		list->SetInnerRML(rml);
		std::map<uint32_t, Rml::Element*> controls;
		Rml::ElementList found;
		list->QuerySelectorAll(found, "[parameter]");
		for (Rml::Element* control : found)
			controls[control->GetAttribute<uint32_t>("parameter", 0)] = control;
		for (Parameter& each : m_parameters)
			if (const auto control = controls.find(each.id); control != controls.end())
				each.control = control->second->GetObserverPtr();
		// The envelopes' node parameters follow their node counts (docs/features/sampler-track.md).
		const std::array<const char*, 3> counts = {
			"Pitch envelope node count", "Filter envelope node count", "Amp envelope node count"};
		for (size_t envelope = 0; envelope < counts.size(); ++envelope)
			if (const Parameter* count = parameter(counts[envelope]))
				m_envelopeBase[envelope] = count->id;
		readTrim();
		show();
	}

	// The sample is the part of the file that Trim Sample leaves (p. 715), as the sampler rounds it; another part
	// shows whole.
	void SamplerPanel::readTrim()
	{
		const double start = std::clamp(value("Trim start"), 0.0, 1.0);
		const double end = parameter("Trim end") != nullptr ? std::clamp(value("Trim end"), start, 1.0) : 1.0;
		const auto frames = static_cast<double>(m_fileLength);
		const int64_t from = std::clamp<int64_t>(std::llround(start * frames), 0, m_fileLength);
		const int64_t length =
			std::max<int64_t>(std::clamp<int64_t>(std::llround(end * frames), 0, m_fileLength) - from, 0);
		if (from != m_trimFrom || length != m_length)
		{
			m_viewStart = 0.0;
			m_viewWidth = 1.0;
			m_gain = 1.0;
			m_selectedFrom = m_selectedTo = 0.0; // the range selected was a part of the sample before
		}
		m_trimFrom = from;
		m_length = length;
	}

	const SamplerPanel::Parameter* SamplerPanel::parameter(const std::string& name) const
	{
		const auto found = std::find_if(
			m_parameters.begin(), m_parameters.end(), [&](const Parameter& each) { return each.name == name; });
		return found == m_parameters.end() ? nullptr : &*found;
	}

	double SamplerPanel::value(const std::string& name) const
	{
		const Parameter* found = parameter(name);
		if (found == nullptr)
			return 0.0;
		// A parameter whose change is on its way keeps what the user gave it, not the engine's older value, also after
		// another sampler track showed meanwhile (#1471).
		if (const Json* shown = m_channel.is_object() ? m_binding.shown(stepKey(found->id), m_read) : nullptr)
			return shown->get<double>();
		// Likewise for a bar's drag, which changes two parameters in one step.
		for (const Bar& bar : g_bars)
		{
			const Json* moved = m_channel.is_object() && (name == bar.from || name == bar.to)
				? m_binding.shown(barKey(bar.id), m_read)
				: nullptr;
			if (moved != nullptr && moved->is_object() && moved->contains(name))
				return moved->at(name).get<double>();
		}
		const auto set = m_values.find(found->id);
		return set != m_values.end() ? set->second : found->defaultValue;
	}

	std::string SamplerPanel::stepKey(uint32_t id) const
	{
		return m_stepOwner + "channel " + m_channel.value("id", Json()).dump() + " instrument " + std::to_string(id);
	}

	std::string SamplerPanel::barKey(const std::string& bar) const
	{
		return m_stepOwner + "channel " + m_channel.value("id", Json()).dump() + " bar " + bar;
	}

	void SamplerPanel::readValues()
	{
		m_values.clear();
		if (m_channel.is_object())
			for (const Json& item :
				m_binding.playing(m_channel, "instrumentParameters").value("instrumentParameters", Json::array()))
				m_values[item.at("parameter").get<uint32_t>()] = item.at("value").get<double>();
	}

	void SamplerPanel::update(uint64_t track, const Json& project, uint64_t loads, uint64_t read)
	{
		m_read = read;
		if (m_received && now() - m_receivedAt >= g_receivedSeconds)
		{
			m_received = false;
			setClass(find("sampler-received"), "lit", false);
		}
		// The waveform's columns and the ruler follow their widths once they are laid out, and whenever they change.
		Rml::Element* wave = m_root ? m_root->QuerySelector(".sampler-wave") : nullptr;
		Rml::Element* ruler = m_root ? m_root->QuerySelector(".sampler-ruler") : nullptr;
		if (wave != nullptr && ruler != nullptr && m_media != 0 &&
			(wave->GetClientWidth() != m_askedWidth || ruler->GetClientWidth() != m_rulerWidth))
			showView();
		if (track == m_selected && loads == m_loads)
			return;
		m_selected = track;
		if (loads != m_loads)
			readTimeContext(project, m_time);
		m_loads = loads;
		const Json* found = findIn(project, "tracks", track);
		const Json* channel = found == nullptr ? nullptr : findIn(project, "channels", found->value("channel", Json()));
		if (channel != nullptr && channel->value("instrument", std::string()) != "sampler")
			channel = nullptr;
		if ((channel != nullptr ? track : 0) != m_track)
		{
			showMessage(""); // what failed concerned the track shown before
			m_selectedFrom = m_selectedTo = 0.0;
			m_nodeSelection = {};
			m_nodeFocus = {-1, -1, -1};
		}
		m_track = channel != nullptr ? track : 0;
		showHistory();
		m_channel = channel != nullptr ? *channel : Json();
		listen(m_track != 0);
		readValues();
		m_lanes.clear();
		m_reading = true;
		if (const auto lanes = project.find("automation"); channel != nullptr && lanes != project.end())
			for (const Json& lane : *lanes)
				if (lane.at("track") == track)
				{
					m_lanes.push_back(lane.at("id").get<uint64_t>());
					m_reading = m_reading && lane.at("read").get<bool>();
				}
		m_reading = m_reading && !m_lanes.empty();
		uint64_t media = 0;
		int64_t length = 0;
		std::string file = m_strings.text("sampler.noSample");
		const Json* clip = channel == nullptr ? nullptr : findIn(project, "clips", channel->value("sample", Json()));
		if (const Json* medium = clip == nullptr ? nullptr : findIn(project, "media", clip->at("media")))
		{
			media = medium->at("id").get<uint64_t>();
			length = medium->at("length").get<int64_t>();
			m_mediaChannels = std::max(medium->value("channels", 1), 1);
			m_sampleRate = std::max(medium->value("sampleRate", 48000.0), 1.0);
			file = clip->value("name", std::string());
		}
		setText(find("sampler-file"), file);
		if (media != m_media)
			m_length = -1; // another sample shows whole
		m_media = media;
		m_fileLength = length;
		readTrim();
		show();
	}

	void SamplerPanel::show()
	{
		Rml::Element* root = find("sampler-panel");
		if (root == nullptr)
			return;
		setClass(root, "empty", m_track == 0);
		m_showing = true;
		for (const Parameter& each : m_parameters)
		{
			Rml::Element* control = each.control.get();
			if (control == nullptr)
				continue;
			const double shown = value(each.name);
			if (each.options == std::vector<std::string>{"Off", "On"})
			{
				setChecked(control, shown >= 0.5);
			}
			else if (!each.options.empty())
			{
				widgets::Options options;
				for (size_t i = 0; i < each.options.size(); ++i)
					options.emplace_back(std::to_string(i), each.options[i]);
				widgets::fill(*control, options, std::to_string(std::lround(shown)));
			}
			else if (std::abs(widgets::number(*control, "value", static_cast<float>(shown) + 1.0F) - shown) > 1e-6)
			{
				control->SetAttribute("value", widgets::format(static_cast<float>(shown)));
			}
		}
		// Quality and Turntable are only available while Warp is off (p. 718); with Warp on, the engine transposes
		// the stretched sample with Standard. The Formant setting needs Warp in a mode but Music (p. 719).
		const bool warped = value("Warp") >= 0.5;
		const bool formants = warped && std::lround(value("Warp mode")) != 0;
		for (const Parameter& each : m_parameters)
		{
			const bool quality = each.name == "Quality" || each.name == "Turntable";
			if (!quality && each.name != "Formant")
				continue;
			if (Rml::Element* control = each.control.get())
			{
				if (quality ? warped : !formants)
					control->SetAttribute("disabled", "");
				else
					control->RemoveAttribute("disabled");
			}
		}
		setChecked(find("sampler-lock"), m_lock);
		const bool settingsB = m_channel.is_object() && m_channel.value("settingsB", false);
		setChecked(find("sampler-ab"), settingsB);
		setText(find("sampler-ab"), m_strings.text(settingsB ? "sampler.settingsB" : "sampler.settingsA"));
		setChecked(find("sampler-read"), m_reading);
		if (Rml::Element* read = find("sampler-read");
			read != nullptr && read->HasAttribute("disabled") != m_lanes.empty())
		{
			if (m_lanes.empty())
				read->SetAttribute("disabled", "");
			else
				read->RemoveAttribute("disabled");
		}
		setChecked(find("sampler-zero"), m_snapToZero);
		// Trim Sample, not in Slice playback mode (p. 715), and Revert to Full Sample while it is trimmed.
		const auto enable = [this](const std::string& id, bool enabled)
		{
			Rml::Element* button = find(id);
			if (button == nullptr || button->HasAttribute("disabled") != enabled)
				return;
			if (enabled)
				button->RemoveAttribute("disabled");
			else
				button->SetAttribute("disabled", "");
		};
		// Only in Normal playback mode: sampler.trim refuses both in Slice mode (p. 715).
		const bool trimmable = m_media != 0 && value("Playback mode") < 0.5;
		enable("sampler-trim", trimmable);
		enable("sampler-full", trimmable && (value("Trim start") > 0.0 || value("Trim end") < 1.0));
		// Drag MIDI Phrase to Project, only in Slice playback mode (p. 720): the event display makes the part of the
		// track its phrase attribute names where it is dropped (sampler.slicePhrase).
		const bool phrase = m_media != 0 && !trimmable;
		enable("sampler-phrase", phrase);
		if (Rml::Element* button = find("sampler-phrase"))
		{
			if (phrase)
				button->SetAttribute("phrase", std::to_string(m_track));
			else if (button->HasAttribute("phrase"))
				button->RemoveAttribute("phrase");
		}
		if (Rml::Element* format = find("sampler-ruler-format"))
			widgets::fill(*format,
				{{"barsBeats", m_strings.text("sampler.rulerBarsBeats")},
					{"seconds", m_strings.text("sampler.rulerSeconds")},
					{"samples", m_strings.text("sampler.rulerSamples")}},
				m_rulerFormat);
		if (Rml::Element* level = find("sampler-level"); level != nullptr &&
			std::abs(widgets::number(*level, "value", static_cast<float>(m_level) + 1.0F) - m_level) > 1e-6)
			level->SetAttribute("value", widgets::format(static_cast<float>(m_level)));
		m_showing = false;
		if (const Rml::Element* handles = find("sampler-handles"))
			for (int i = 0; i < handles->GetNumChildren(); ++i)
			{
				Rml::Element* handle = handles->GetChild(i);
				const auto id = handle->GetAttribute<Rml::String>("handle", "");
				const Handle* found = handleOf(id);
				if (found == nullptr)
					continue;
				const double key = std::clamp(std::round(value(found->parameter)), 0.0, g_keys - 1.0);
				handle->SetProperty(Rml::PropertyId::Left, percent(key / g_keys));
				setClass(handle, "dragged", id == m_handle);
			}
		if (const Rml::Element* keyboard = find("sampler-keyboard"))
		{
			const long rootKey = std::lround(value("Root key"));
			const long low = std::lround(value("Key low"));
			const long high = std::lround(value("Key high"));
			for (int key = 0; key < keyboard->GetNumChildren(); ++key)
			{
				Rml::Element* element = keyboard->GetChild(key);
				setClass(element, "root", key == rootKey);
				setClass(element, "outside", key < low || key > high);
			}
		}
		showEnvelopes();
		showView();
	}

	// Where a position on the display, a share of the sample from its start, lies in the part shown: 0 at its left
	// edge, 1 at its right one.
	double SamplerPanel::viewed(double position) const
	{
		return (position - m_viewStart) / m_viewWidth;
	}

	// The ruler, the waveform and the zoom sliders for the part of the sample shown (p. 717), the markers in it, and
	// the peaks for it.
	void SamplerPanel::showView()
	{
		Rml::Element* root = m_root.get();
		if (root == nullptr)
			return;
		const Rml::Context* context = root->GetContext();
		const double ratio = context == nullptr ? 1.0 : context->GetDensityIndependentPixelRatio();
		const double seconds = static_cast<double>(m_length) / m_sampleRate;
		if (auto* ruler = dynamic_cast<Ruler*>(root->QuerySelector(".sampler-ruler")))
		{
			// The sample's time from its start, at its own rate, with the project's tempo for bars and beats.
			TimeContext time = m_time;
			time.sampleRate = m_sampleRate;
			time.startTime = 0.0;
			time.sampleStart = 0.0;
			time.barOffset = 0;
			time.barShift = 0;
			ruler->setScale(rulerScale(timeFormatFromName(m_rulerFormat).value_or(TimeFormat::Seconds), time));
			ruler->SetAttribute("format", m_rulerFormat);
			ruler->SetAttribute("start", Rml::CreateString("%.17g", m_viewStart * seconds));
			m_rulerWidth = ruler->GetClientWidth();
			if (m_rulerWidth > 0.0F)
				ruler->SetAttribute("scale", Rml::CreateString("%.17g", m_viewWidth * seconds * ratio / m_rulerWidth));
		}
		if (auto* wave = dynamic_cast<Waveform*>(root->QuerySelector(".sampler-wave")))
		{
			m_askedWidth = wave->GetClientWidth();
			wave->SetAttribute("start", m_viewStart * static_cast<double>(m_length));
			if (m_askedWidth > 0.0F)
				wave->SetAttribute("scale", m_viewWidth * static_cast<double>(m_length) * ratio / m_askedWidth);
			wave->SetAttribute("gain", m_gain);
		}
		const double minimum = minimumWidth();
		m_showing = true;
		const auto setValue = [](Rml::Element* element, double value)
		{
			if (element != nullptr && !element->IsPseudoClassSet("active") &&
				std::abs(element->GetAttribute<double>("value", 0.0) - value) > 1e-6)
				element->SetAttribute("value", value);
		};
		setValue(find("sampler-scroll"), m_viewWidth < 1.0 ? m_viewStart / (1.0 - m_viewWidth) : 0.0);
		setValue(find("sampler-horizontal-zoom"), minimum < 1.0 ? std::log(m_viewWidth) / std::log(minimum) : 0.0);
		setValue(find("sampler-vertical-zoom"), -std::log2(m_gain));
		m_showing = false;
		showMarkers();
		ask();
	}

	// The narrowest view, as a share of the sample: 64 frames, or the whole sample when it is shorter.
	double SamplerPanel::minimumWidth() const
	{
		return m_length > 64 ? 64.0 / static_cast<double>(m_length) : 1.0;
	}

	// The horizontal zoom shows from the whole sample down to 64 frames around the middle of what it showed, the
	// scroll slider moves that along the sample, and the vertical zoom raises the waveform up to 64 times.
	void SamplerPanel::zoom(const std::string& slider, double value)
	{
		if (slider == "sampler-vertical-zoom")
		{
			m_gain = std::exp2(-std::clamp(value, -6.0, 0.0));
		}
		else if (slider == "sampler-horizontal-zoom")
		{
			const double middle = m_viewStart + (m_viewWidth / 2.0);
			m_viewWidth = std::pow(minimumWidth(), std::clamp(value, 0.0, 1.0));
			m_viewStart = middle - (m_viewWidth / 2.0);
		}
		else
		{
			m_viewStart = std::clamp(value, 0.0, 1.0) * (1.0 - m_viewWidth);
		}
		m_viewStart = std::clamp(m_viewStart, 0.0, 1.0 - m_viewWidth);
		showView();
	}

	// The zoom's key commands halve or double the part shown around its middle, as far as the horizontal zoom goes,
	// or the waveform's gain from 1 to 64 times, as the vertical zoom does; Zoom Full shows the whole sample.
	void SamplerPanel::zoomBy(const std::string& action)
	{
		if (!canZoom())
			return;
		const double middle = m_viewStart + (m_viewWidth / 2.0);
		if (action == "in" || action == "out")
			m_viewWidth = std::clamp(action == "in" ? m_viewWidth / 2.0 : m_viewWidth * 2.0, minimumWidth(), 1.0);
		else if (action == "full")
			m_viewWidth = 1.0;
		else if (action == "inVertically" || action == "outVertically")
			m_gain = std::clamp(action == "inVertically" ? m_gain * 2.0 : m_gain / 2.0, 1.0, 64.0);
		m_viewStart = std::clamp(middle - (m_viewWidth / 2.0), 0.0, 1.0 - m_viewWidth);
		showView();
	}

	// Places the markers, the loop, the shades outside the start and end and the range selected for Trim Sample (off
	// without one), in percent of the part of the sample shown: geometry from the parameters and the selection.
	// Reversed, the sampler counts the markers from the sample's end (docs/features/sampler-track.md).
	void SamplerPanel::showMarkers()
	{
		Rml::Element* display = find("sampler-display");
		if (display == nullptr)
			return;
		const bool reverse = value("Reverse") >= 0.5;
		const auto at = [&](const std::string& name)
		{
			const double share = std::clamp(markerShare(name), 0.0, 1.0);
			return reverse ? 1.0 - share : share;
		};
		// A range between two positions, within the part shown: its left edge and width there.
		const auto range = [&](double first, double second)
		{
			const double left = std::clamp(viewed(std::min(first, second)), 0.0, 1.0);
			return std::make_pair(left, std::clamp(viewed(std::max(first, second)), 0.0, 1.0) - left);
		};
		Rml::ElementList markers;
		display->QuerySelectorAll(markers, ".sampler-marker");
		const bool looping = std::lround(value("Loop mode")) != 0;
		for (Rml::Element* marker : markers)
		{
			const auto name = marker->GetAttribute<Rml::String>("marker", "");
			const double shown = viewed(at(name));
			marker->SetProperty(Rml::PropertyId::Left, percent(shown));
			setClass(marker, "out-of-view", shown < 0.0 || shown > 1.0);
			setClass(marker, "dragged", name == m_dragged);
			setClass(marker, "off", !looping && name.rfind("Loop", 0) == 0);
		}
		for (const Bar& bar : g_bars)
		{
			Rml::Element* element = display->QuerySelector(std::string(".sampler-bar[bar=") + bar.id + "]");
			if (element == nullptr)
				continue;
			const auto [left, width] = range(at(bar.from), at(bar.to));
			element->SetProperty(Rml::PropertyId::Left, percent(left));
			element->SetProperty(Rml::PropertyId::Width, percent(width));
			setClass(element, "dragged", bar.id == m_bar);
			setClass(element, "off", !looping && std::string(bar.id) == "loop");
		}
		const double start = std::clamp(viewed(std::min(at("Start"), at("End"))), 0.0, 1.0);
		const double end = std::clamp(viewed(std::max(at("Start"), at("End"))), 0.0, 1.0);
		if (Rml::Element* before = display->QuerySelector(".sampler-before"))
			before->SetProperty(Rml::PropertyId::Width, percent(start));
		if (Rml::Element* after = display->QuerySelector(".sampler-after"))
		{
			after->SetProperty(Rml::PropertyId::Left, percent(end));
			after->SetProperty(Rml::PropertyId::Width, percent(1.0 - end));
		}
		if (Rml::Element* loop = display->QuerySelector(".sampler-loop"))
		{
			const auto [left, width] = range(at("Loop start"), at("Loop end"));
			loop->SetProperty(Rml::PropertyId::Left, percent(left));
			loop->SetProperty(Rml::PropertyId::Width, percent(width));
			setClass(loop, "off", !looping);
		}
		if (Rml::Element* selection = display->QuerySelector(".sampler-selection"))
		{
			const auto [left, width] = range(m_selectedFrom, m_selectedTo);
			selection->SetProperty(Rml::PropertyId::Left, percent(left));
			selection->SetProperty(Rml::PropertyId::Width, percent(width));
			setClass(selection, "off", !(m_selectedTo > m_selectedFrom));
		}
		// Manual slicing's markers (p. 720), where the user put them, while Manual mode makes them the slices.
		const std::vector<double> manual = value("Playback mode") >= 0.5 && std::lround(value("Slice mode")) >= 2
			? sliceMarkers()
			: std::vector<double>();
		Rml::ElementList slices;
		display->QuerySelectorAll(slices, ".sampler-slice");
		for (Rml::Element* element : slices)
		{
			const int index = element->GetAttribute<int>("slice", -1);
			const bool shown = index >= 0 && index < static_cast<int>(manual.size());
			setClass(element, "off", !shown);
			if (!shown)
				continue;
			const double share = manual[static_cast<size_t>(index)];
			const double left = viewed(reverse ? 1.0 - share : share);
			element->SetProperty(Rml::PropertyId::Left, percent(left));
			setClass(element, "out-of-view", left < 0.0 || left > 1.0);
			setClass(element, "dragged", index == m_slice);
		}
	}

	// Asks media.peaks for the part of the sample shown, a column per pixel of the display, unless it asked for that
	// last; one question in flight, and what changed meanwhile is asked once it is answered.
	void SamplerPanel::ask()
	{
		Rml::Element* root = m_root.get();
		auto* wave = dynamic_cast<Waveform*>(root == nullptr ? nullptr : root->QuerySelector(".sampler-wave"));
		if (wave == nullptr)
			return;
		if (m_media == 0 || m_length < 1)
		{
			wave->setPeaks({}, {});
			m_asked = {};
			return;
		}
		if (m_asking)
		{
			m_again = true;
			return;
		}
		const float width = wave->GetClientWidth();
		if (!(width > 0.0F))
			return;
		const auto length = static_cast<double>(m_length);
		const int64_t from = std::clamp<int64_t>(std::llround(std::floor(m_viewStart * length)), 0, m_length - 1);
		const int64_t to =
			std::clamp<int64_t>(std::llround(std::ceil((m_viewStart + m_viewWidth) * length)), from + 1, m_length);
		const int64_t pixels =
			std::clamp<int64_t>(std::lround(width), 1, std::min(g_maxPixels, g_maxColumnValues / m_mediaChannels));
		const std::array<int64_t, 4> asked = {
			static_cast<int64_t>(m_media), m_trimFrom + from, m_trimFrom + to, pixels};
		if (asked == m_asked)
			return;
		m_asked = asked;
		m_asking = true;
		m_binding.send("media.peaks",
			{{"media", m_media}, {"start", m_trimFrom + from}, {"frames", to - from}, {"pixels", pixels}},
			[this, alive = std::weak_ptr<bool>(m_alive), media = m_media, from, to](const engine::Result& result)
			{
				if (alive.expired())
					return;
				m_asking = false;
				Rml::Element* shown = m_root ? m_root->QuerySelector(".sampler-wave") : nullptr;
				if (auto* waveform = dynamic_cast<Waveform*>(shown);
					waveform != nullptr && result.ok() && media == m_media)
				{
					std::vector<PeakColumns> columns;
					for (const Json& channel : result.value.at("channels"))
						columns.push_back({channel.at("min").get<std::vector<int16_t>>(),
							channel.at("max").get<std::vector<int16_t>>()});
					waveform->setPeaks({static_cast<double>(from), static_cast<double>(to - from)}, std::move(columns));
				}
				if (std::exchange(m_again, false) || media != m_media)
					ask();
			});
	}

	void SamplerPanel::set(uint32_t id, double value, int gesture)
	{
		if (!m_channel.is_object())
			return;
		const auto found = std::find_if(
			m_parameters.begin(), m_parameters.end(), [id](const Parameter& each) { return each.id == id; });
		const Json step = {{"command", "parameter.set"},
			{"parameters",
				{{"channel", m_channel.at("id")}, {"target", {{"type", "instrument"}, {"parameter", id}}},
					{"value", value}}}};
		Json steps = Json::array({step});
		// The transient slicing modes find their markers when the settings they follow change (p. 720), Start, End and
		// Reverse among them: in the same undo step, sampler.slices finds them again.
		const std::string name = found != m_parameters.end() ? found->name : "";
		const bool slicing = name == "Slice mode" || name == "Sample tempo" || name == "Grid" ||
			name == "Slice threshold" || name == "Slice min length" || name == "Slice grid catch" || name == "Start" ||
			name == "End" || name == "Reverse";
		if (slicing && std::lround(name == "Slice mode" ? value : this->value("Slice mode")) >= 3)
			steps.push_back({{"command", "sampler.slices"}, {"parameters", {{"track", m_track}, {"detect", true}}}});
		m_binding.sendStep(gesture, stepKey(id), "Change " + (found != m_parameters.end() ? found->name : "Sampler"),
			steps, {}, value);
	}

	// The longest crossfade the sampler plays: no longer than the loop and than what lies between Start and the loop's
	// start, the loop within Start and End (Sampler::loopOf).
	double SamplerPanel::crossfadeLimit() const
	{
		const double start = value("Start");
		const double end = std::max(value("End"), start);
		const double loopStart = std::clamp(value("Loop start"), start, end);
		const double loopEnd = std::clamp(value("Loop end"), start, end);
		return std::max(std::min(loopEnd - loopStart, loopStart - start), 0.0);
	}

	// Where a marker lies, a share of the sample: a fade's or the crossfade's at the end of its length, which is no
	// longer than the range or than the crossfade the sampler plays.
	double SamplerPanel::markerShare(const std::string& marker) const
	{
		const double range = std::max(value("End") - value("Start"), 0.0);
		if (marker == "Fade in")
			return value("Start") + std::clamp(value("Fade in"), 0.0, range);
		if (marker == "Fade out")
			return value("End") - std::clamp(value("Fade out"), 0.0, range);
		if (marker == "Loop crossfade")
			return value("Loop end") - std::clamp(value("Loop crossfade"), 0.0, crossfadeLimit());
		return value(marker);
	}

	// Moves the marker dragged to the mouse: Start stays before End, and the loop's start before its end; the fades
	// and the crossfade take the length from their marker's own end, no longer than the range or than the crossfade
	// the sampler plays.
	void SamplerPanel::drag(const Rml::Event& event)
	{
		const Parameter* dragged = parameter(m_dragged);
		if (dragged == nullptr)
			return;
		const double x = mouseShare(event.GetParameter<float>("mouse_x", 0.0F));
		double share = value("Reverse") >= 0.5 ? 1.0 - x : x;
		const double range = std::max(value("End") - value("Start"), 0.0);
		if (m_dragged == "Fade in")
			share = std::clamp(share - value("Start"), 0.0, range);
		else if (m_dragged == "Fade out")
			share = std::clamp(value("End") - share, 0.0, range);
		else if (m_dragged == "Loop crossfade")
			share = std::clamp(value("Loop end") - share, 0.0, crossfadeLimit());
		else
			share = ordered(m_dragged, share);
		set(dragged->id, share, m_gesture);
		showMarkers();
	}

	// Where the mouse is over the display, at mouseX in the window, a share of the sample from its start, within the
	// part shown.
	double SamplerPanel::mouseShare(float mouseX) const
	{
		Rml::Element* display = find("sampler-display");
		const float width = display == nullptr ? 0.0F : display->GetClientWidth();
		if (!(width > 0.0F))
			return m_viewStart;
		const double x = (mouseX - display->GetAbsoluteLeft()) / static_cast<double>(width);
		return m_viewStart + (std::clamp(x, 0.0, 1.0) * m_viewWidth);
	}

	// Trim Sample, to the range selected in the display or else to Start and End, or Revert to Full Sample (p. 715).
	// The range goes to sampler.trim counted from the sample's end while Reverse is on, as Start and End are, and with
	// Snap to Zero Crossing its ends where the sample crosses zero (p. 713).
	void SamplerPanel::trim(bool full)
	{
		const auto send = [this, track = m_track, full](const Json& parameters)
		{
			m_binding.send("sampler.trim", parameters,
				[this, alive = std::weak_ptr<bool>(m_alive), track, full](const engine::Result& result)
				{
					if (!alive.expired() && track == m_track)
					{
						if (result.ok())
							showMessage("");
						else
							showError(full ? "sampler.revertFailed" : "sampler.trimFailed", result.error);
					}
				});
		};
		if (full || !(m_selectedTo > m_selectedFrom))
		{
			send({{"track", m_track}, {"full", full}});
			return;
		}
		const bool reverse = value("Reverse") >= 0.5;
		const double first = reverse ? 1.0 - m_selectedTo : m_selectedFrom;
		const double last = reverse ? 1.0 - m_selectedFrom : m_selectedTo;
		if (!m_snapToZero)
		{
			send({{"track", m_track}, {"start", first}, {"end", last}});
			return;
		}
		// What the user does next, e.g. an undo, waits for the trim (sendAwaited).
		m_binding.sendAwaited("sampler.zeroCrossings", {{"track", m_track}, {"positions", {first, last}}},
			[this, alive = std::weak_ptr<bool>(m_alive), send, track = m_track, first, last](
				const engine::Result& result)
			{
				if (alive.expired() || track != m_track)
					return;
				const Json snapped = result.ok() ? result.value.at("positions") : Json{first, last};
				send({{"track", track}, {"start", snapped.at(0)}, {"end", snapped.at(1)}});
			});
	}

	// A position's share kept in order: Start before End, and the loop's start before its end.
	double SamplerPanel::ordered(const std::string& marker, double share) const
	{
		if (marker == "Start")
			return std::min(share, value("End"));
		if (marker == "End")
			return std::max(share, value("Start"));
		if (marker == "Loop start")
			return std::min(share, value("Loop end"));
		return std::max(share, value("Loop start"));
	}

	// With Snap to Zero Crossing, a marker's drag ends where the sample crosses zero nearest to where it was let go
	// (sampler.zeroCrossings), in the drag's undo step. Key commands, such as an undo right after the drag, wait for it
	// (sendAwaited); the panel's own mouse input doesn't.
	void SamplerPanel::snapToZero(const std::string& marker, int gesture)
	{
		const Parameter* found = parameter(marker);
		if (found == nullptr || m_track == 0)
			return;
		m_binding.sendAwaited("sampler.zeroCrossings", {{"track", m_track}, {"positions", {value(marker)}}},
			[this, alive = std::weak_ptr<bool>(m_alive), marker, gesture, track = m_track, id = found->id](
				const engine::Result& result)
			{
				if (alive.expired())
					return;
				if (result.ok() && track == m_track)
					set(id, ordered(marker, result.value.at("positions").at(0).get<double>()), gesture);
				m_binding.endGesture(gesture);
				if (!result.ok() || track != m_track)
					return;
				showMarkers();
			});
	}

	// A bar's drag likewise ends with both its markers where the sample crosses zero, in one query and the drag's step.
	void SamplerPanel::snapBarToZero(const std::string& id, int gesture)
	{
		const Bar* bar = barOf(id);
		if (bar == nullptr || m_track == 0)
			return;
		m_binding.sendAwaited("sampler.zeroCrossings",
			{{"track", m_track}, {"positions", {value(bar->from), value(bar->to)}}},
			[this, alive = std::weak_ptr<bool>(m_alive), id, gesture, track = m_track](const engine::Result& result)
			{
				if (alive.expired())
					return;
				if (result.ok() && track == m_track)
				{
					const Json& positions = result.value.at("positions");
					setBar(id, positions.at(0).get<double>(), positions.at(1).get<double>(), gesture);
				}
				m_binding.endGesture(gesture);
				if (!result.ok() || track != m_track)
					return;
				showMarkers();
			});
	}

	// Turns midi.activity on or off for the indicator, and asks which MIDI inputs aren't among all MIDI inputs, which
	// it leaves out.
	void SamplerPanel::listen(bool on)
	{
		if (on == m_listening)
			return;
		m_listening = on;
		m_binding.send("midi.activityListen", {{"on", on}, {"listener", m_stepOwner}});
		if (on)
			m_binding.send("midi.ports", Json::object(),
				[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (!alive.expired() && result.ok())
						readPorts(result.value);
				});
	}

	void SamplerPanel::readPorts(const Json& ports)
	{
		m_notInAllInputs.clear();
		for (const Json& port : ports.value("ports", Json::array()))
			if (port.value("input", false) && !port.value("inAllInputs", true))
				m_notInAllInputs.insert(port.value("backend", std::string()) + " " + port.value("id", std::string()));
	}

	// Lights the indicator at a note-on or a controller that the track's MIDI input, all MIDI inputs or a single port
	// (#641), receives.
	void SamplerPanel::received(const Json& activity)
	{
		if (m_track == 0)
			return;
		const std::string from = m_channel.value("midiInput", std::string("all"));
		for (const Json& message : activity.value("received", Json::array()))
		{
			const auto bytes = message.value("bytes", std::vector<int>());
			const int status = bytes.empty() ? 0 : bytes[0] & 0xF0;
			const bool lights = status == 0xB0 || (status == 0x90 && bytes.size() > 2 && bytes[2] > 0);
			const std::string backend = message.value("backend", std::string());
			const std::string id = message.value("id", std::string());
			const bool fromInput =
				from == "all" ? m_notInAllInputs.count(backend + " " += id) == 0 : from == (backend + "/in/" += id);
			if (!lights || !fromInput)
				continue;
			m_received = true;
			m_receivedAt = now();
			Rml::Element* indicator = find("sampler-received");
			setClass(indicator, "lit", true);
			// The UI updates again then, and update puts it out.
			if (Rml::Context* context = indicator != nullptr ? indicator->GetContext() : nullptr)
				context->RequestNextUpdate(g_receivedSeconds);
			return;
		}
	}

	// Moves the two markers of the bar dragged by as far as the mouse went since the drag began, keeping their
	// distance and both within the sample, in one step.
	void SamplerPanel::dragBar(const Rml::Event& event)
	{
		Rml::Element* display = find("sampler-display");
		const float width = display == nullptr ? 0.0F : display->GetClientWidth();
		if (!(width > 0.0F))
			return;
		const double moved =
			(event.GetParameter<float>("mouse_x", 0.0F) - m_barMouse) / static_cast<double>(width) * m_viewWidth;
		const double shift = std::clamp(value("Reverse") >= 0.5 ? -moved : moved, -std::min(m_barFrom, m_barTo),
			1.0 - std::max(m_barFrom, m_barTo));
		setBar(m_bar, std::clamp(m_barFrom + shift, 0.0, 1.0), std::clamp(m_barTo + shift, 0.0, 1.0), m_gesture);
		showMarkers();
	}

	// Sets the two markers of a bar in one step.
	void SamplerPanel::setBar(const std::string& id, double first, double second, int gesture)
	{
		const Bar* bar = barOf(id);
		const Parameter* from = bar == nullptr ? nullptr : parameter(bar->from);
		const Parameter* to = bar == nullptr ? nullptr : parameter(bar->to);
		if (from == nullptr || to == nullptr || !m_channel.is_object())
			return;
		const auto command = [this](uint32_t parameter, double share)
		{
			return Json{{"command", "parameter.set"},
				{"parameters",
					{{"channel", m_channel.at("id")}, {"target", {{"type", "instrument"}, {"parameter", parameter}}},
						{"value", share}}}};
		};
		Json steps = Json::array({command(from->id, first), command(to->id, second)});
		// The range's ends change where a transient mode finds its markers (p. 720).
		if (bar->id == std::string("range") && std::lround(value("Slice mode")) >= 3)
			steps.push_back({{"command", "sampler.slices"}, {"parameters", {{"track", m_track}, {"detect", true}}}});
		m_binding.sendStep(gesture, barKey(bar->id), std::string("Move ") + bar->from + " and " + bar->to, steps, {},
			Json{{bar->from, first}, {bar->to, second}});
	}

	// Manual slicing's markers (p. 720), a share of the sample each: what the panel's drags of them showed, while they
	// are on their way, else the channel's.
	std::vector<double> SamplerPanel::sliceMarkers() const
	{
		std::vector<double> markers;
		if (m_channel.is_object())
			if (const Json* shown = m_binding.shown(sliceKey(), m_read); shown != nullptr && shown->is_array())
			{
				for (const Json& marker : *shown)
					markers.push_back(marker.get<double>());
				return markers;
			}
		const int count = std::clamp(static_cast<int>(std::lround(value("Slice marker count"))), 0, g_maxSliceMarkers);
		for (int index = 0; index < count; ++index)
			markers.push_back(std::clamp(value("Slice marker " + std::to_string(index + 1)), 0.0, 1.0));
		return markers;
	}

	std::string SamplerPanel::sliceKey() const
	{
		return m_stepOwner + "channel " + m_channel.value("id", Json()).dump() + " slices";
	}

	// Sets the markers in one step of the gesture, as sampler.slices does (reference manual p. 720).
	void SamplerPanel::sendSlices(const std::vector<double>& markers, int gesture, const std::string& description)
	{
		if (!m_channel.is_object())
			return;
		const Json list = markers;
		const Json command = {{"command", "sampler.slices"}, {"parameters", {{"track", m_track}, {"markers", list}}}};
		m_binding.sendStep(gesture, sliceKey(), description, Json::array({command}), {}, list);
	}

	// Moves the manual slice marker dragged to the mouse, between its neighbours and Start and End.
	void SamplerPanel::dragSlice(const Rml::Event& event)
	{
		std::vector<double> markers = sliceMarkers();
		if (m_slice < 0 || m_slice >= static_cast<int>(markers.size()))
			return;
		const double x = mouseShare(event.GetParameter<float>("mouse_x", 0.0F));
		const double start = std::clamp(value("Start"), 0.0, 1.0);
		const double end = std::clamp(value("End"), start, 1.0);
		const double low = m_slice > 0 ? markers[static_cast<size_t>(m_slice) - 1] : start;
		const double high =
			m_slice + 1 < static_cast<int>(markers.size()) ? markers[static_cast<size_t>(m_slice) + 1] : end;
		const double share = std::clamp(value("Reverse") >= 0.5 ? 1.0 - x : x, low, high);
		if (std::abs(share - markers[static_cast<size_t>(m_slice)]) <= 1e-9)
			return;
		markers[static_cast<size_t>(m_slice)] = share;
		sendSlices(markers, m_gesture, "Move slice marker");
		showMarkers();
	}

	// An Alt-click in the display adds a slice marker where it is, or takes away the one near it (p. 720).
	void SamplerPanel::addOrRemoveSlice(float mouseX)
	{
		Rml::Element* display = find("sampler-display");
		const double start = std::clamp(value("Start"), 0.0, 1.0);
		const double end = std::clamp(value("End"), start, 1.0);
		const double share =
			std::clamp(value("Reverse") >= 0.5 ? 1.0 - mouseShare(mouseX) : mouseShare(mouseX), start, end);
		std::vector<double> markers = sliceMarkers();
		// The marker within a few dp of the click is the one it takes away.
		const float width = display == nullptr ? 0.0F : display->GetClientWidth();
		const Rml::Context* context = m_root.get() == nullptr ? nullptr : m_root->GetContext();
		const double ratio = context == nullptr ? 1.0 : context->GetDensityIndependentPixelRatio();
		const double tolerance =
			width > 0.0F ? (g_dragThreshold * ratio / static_cast<double>(width)) * m_viewWidth : 0.01;
		int nearest = -1;
		double distance = tolerance;
		for (size_t index = 0; index < markers.size(); ++index)
			if (const double each = std::abs(markers[index] - share); each <= distance)
			{
				nearest = static_cast<int>(index);
				distance = each;
			}
		if (nearest >= 0)
			markers.erase(markers.begin() + nearest);
		else if (markers.size() < static_cast<size_t>(g_maxSliceMarkers) && share > start + 1e-6 && share < end - 1e-6)
			markers.insert(std::upper_bound(markers.begin(), markers.end(), share), share);
		else
			return;
		sendSlices(markers, 0, nearest >= 0 ? "Remove slice marker" : "Add slice marker");
		showMarkers();
	}

	// Moves the keyboard's handle dragged to the key under the mouse: the key range's low key stays at or below its
	// high one.
	void SamplerPanel::dragKey(const Rml::Event& event)
	{
		Rml::Element* keyboard = find("sampler-keyboard");
		const Handle* found = handleOf(m_handle);
		const float width = keyboard == nullptr ? 0.0F : keyboard->GetClientWidth();
		const Parameter* dragged = found == nullptr ? nullptr : parameter(found->parameter);
		if (dragged == nullptr || !(width > 0.0F))
			return;
		const double x =
			(event.GetParameter<float>("mouse_x", 0.0F) - keyboard->GetAbsoluteLeft()) / static_cast<double>(width);
		double key = std::clamp(std::floor(x * g_keys), 0.0, g_keys - 1.0);
		if (m_handle == "low")
			key = std::min(key, std::round(value("Key high")));
		else if (m_handle == "high")
			key = std::max(key, std::round(value("Key low")));
		if (key == std::round(value(dragged->name)))
			return;
		set(dragged->id, key, m_gesture);
		show();
	}

	void SamplerPanel::showMessage(const std::string& text)
	{
		Rml::Element* message = find("sampler-message");
		setText(message, text);
		setClass(message, "error", !text.empty());
		if (message != nullptr)
		{
			if (text.empty())
				message->RemoveAttribute("data-i18n-user");
			message->SetAttribute("title", text); // the whole message when the toolbar cuts it short
		}
	}

	void SamplerPanel::showError(const char* id, const std::string& error)
	{
		Rml::Element* message = find("sampler-message");
		if (message == nullptr)
			return;
		message->SetInnerRML(localizedRml(m_strings, id, {{"error", error}}));
		setClass(message, "error", true);
		message->SetAttribute("title", m_strings.text(id, {{"error", error}}));
		message->SetAttribute("data-i18n-user", "");
	}

	void SamplerPanel::load(uint64_t track, const std::string& path, bool keepSettings)
	{
		sendLoad({{"track", track}, {"path", path}, {"keepSettings", keepSettings}});
	}

	bool SamplerPanel::draggingPhrase() const
	{
		const Rml::Element* button = find("sampler-phrase");
		return button != nullptr && button->HasAttribute("phrase") && button->IsPseudoClassSet("active");
	}

	bool SamplerPanel::dropEvent(uint64_t event, const Rml::Element& target)
	{
		if (!within(&target, m_root.get()) || m_track == 0)
			return false;
		sendLoad({{"track", m_track}, {"event", event}, {"keepSettings", m_lock}});
		return true;
	}

	void SamplerPanel::sendLoad(const Json& parameters)
	{
		m_binding.send("sampler.load", parameters,
			[this, alive = std::weak_ptr<bool>(m_alive), track = parameters.at("track").get<uint64_t>()](
				const engine::Result& result)
			{
				if (!alive.expired() && track == m_track)
				{
					if (result.ok())
						showMessage("");
					else
						showError("sampler.loadFailed", result.error);
				}
			});
	}

	void SamplerPanel::applySettings(const Json& settings)
	{
		m_settings = settings.is_object() ? settings : Json::object();
		m_lock = m_settings.value("lockParameters", false);
		m_snapToZero = m_settings.value("snapToZero", false);
		m_level = std::clamp(m_settings.value("normalizeLevel", 0.0), -96.0, 0.0);
		const std::string format = m_settings.value("rulerFormat", std::string("seconds"));
		m_rulerFormat = format == "barsBeats" || format == "samples" ? format : "seconds";
		show();
	}

	void SamplerPanel::saveSettings()
	{
		m_settingsKnown = true; // what settings.get answers now is older
		m_settings["lockParameters"] = m_lock;
		m_settings["snapToZero"] = m_snapToZero;
		m_settings["normalizeLevel"] = m_level;
		m_settings["rulerFormat"] = m_rulerFormat;
		++m_savesSent;
		m_binding.send("settings.set", {{"key", "ui.samplerPanel"}, {"value", m_settings}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& /*result*/)
			{
				if (!alive.expired())
					--m_savesSent;
			});
	}

	void SamplerPanel::ProcessEvent(Rml::Event& event)
	{
		Rml::Element* target = event.GetTargetElement();
		switch (event.GetId())
		{
		case Rml::EventId::Mousedown:
			// The keys go to the key commands of the panel's focus zone, which zoom the display (p. 717).
			if (Rml::Element* panel = find("sampler-panel");
				panel != nullptr && within(target, find("sampler-display")))
				panel->Focus();
			m_pressX = event.GetParameter<float>("mouse_x", 0.0F);
			m_pressY = event.GetParameter<float>("mouse_y", 0.0F);
			if (event.GetParameter("button", 0) == 1)
				pickNode(event, target); // a right click in an envelope's graph: the node its menu works on
			else if (event.GetParameter("button", 0) == 0 && m_track != 0)
				pressNode(event, target, false);
			return;
		case Rml::EventId::Keydown:
			if (envelopeKeyDown(event, target))
				event.StopPropagation();
			return;
		case Rml::EventId::Dragstart:
			if (m_track == 0)
				return;
			if (Rml::Element* node = withAttribute(target, "node"); node != nullptr)
			{
				// An envelope's node (pp. 722-727): the graph's seconds stay as they are while it moves.
				const Rml::Element* graph = withAttribute(node, "envelope-graph");
				m_envelope = graph == nullptr ? -1 : graph->GetAttribute<int>("envelope-graph", -1);
				const int dragged = m_envelope < 0 ? -1 : node->GetAttribute<int>("node", -1);
				if (dragged >= 0)
				{
					m_node = -1; // the span of the graph as it is, not as an earlier drag held it
					m_nodeSpan = envelopeSpan(m_envelope, envelopeView(m_envelope));
					m_node = dragged;
					--m_gesture;
					showEnvelopes();
				}
			}
			else if (target != nullptr && target->GetId().rfind("sampler-envelope-plot-", 0) == 0)
			{
				beginRectangle(*target);
			}
			else if (const Rml::Element* marker = withAttribute(target, "marker"); marker != nullptr)
			{
				m_dragged = marker->GetAttribute<Rml::String>("marker", "");
				--m_gesture;
				showMarkers();
			}
			else if (const Rml::Element* bar = withAttribute(target, "bar"); bar != nullptr)
			{
				m_bar = bar->GetAttribute<Rml::String>("bar", "");
				const Bar* found = barOf(m_bar);
				m_barMouse = event.GetParameter<float>("mouse_x", 0.0F);
				m_barFrom = found == nullptr ? 0.0 : value(found->from);
				m_barTo = found == nullptr ? 0.0 : value(found->to);
				--m_gesture;
				showMarkers();
			}
			else if (const Rml::Element* handle = withAttribute(target, "handle"); handle != nullptr)
			{
				m_handle = handle->GetAttribute<Rml::String>("handle", "");
				--m_gesture;
				show();
			}
			else if (const Rml::Element* slice = withAttribute(target, "slice");
				slice != nullptr && value("Playback mode") >= 0.5 && std::lround(value("Slice mode")) >= 2)
			{
				m_slice = slice->GetAttribute<int>("slice", -1);
				--m_gesture;
				showMarkers();
			}
			else if (target != nullptr && target->GetId() == "sampler-display" && m_length > 0)
			{
				// A drag elsewhere in the display selects a range for Trim Sample (p. 715), from where it was pressed.
				m_selecting = mouseShare(m_pressX);
			}
			return;
		case Rml::EventId::Drag:
			if (m_rectangle)
			{
				dragRectangle(event);
				return;
			}
			if (m_selecting)
			{
				// Only once the mouse moved a few dp from the press: a press that wobbles less is a click.
				const auto mouse = event.GetParameter<float>("mouse_x", 0.0F);
				const Rml::Context* context = m_root.get() == nullptr ? nullptr : m_root->GetContext();
				const double ratio = context == nullptr ? 1.0 : context->GetDensityIndependentPixelRatio();
				m_selectMoved = m_selectMoved || std::abs(mouse - m_pressX) >= g_dragThreshold * ratio;
				if (m_selectMoved)
				{
					const double x = mouseShare(mouse);
					m_selectedFrom = std::min(*m_selecting, x);
					m_selectedTo = std::max(*m_selecting, x);
					showMarkers();
				}
				return;
			}
			if (!m_dragged.empty())
				drag(event);
			else if (!m_bar.empty())
				dragBar(event);
			else if (!m_handle.empty())
				dragKey(event);
			else if (m_slice >= 0)
				dragSlice(event);
			else if (m_node >= 0)
				dragNode(event);
			return;
		case Rml::EventId::Dragend:
			if (const auto* dragged =
					static_cast<const Rml::Element*>(event.GetParameter<void*>("drag_element", nullptr));
				dragged != nullptr && dragged->HasAttribute("phrase") && m_phraseDrop)
			{
				const auto x = event.GetParameter<float>("mouse_x", 0.0F);
				const auto y = event.GetParameter<float>("mouse_y", 0.0F);
				const Rml::Context* context = m_root.get() == nullptr ? nullptr : m_root->GetContext();
				const Rml::Vector2i size = context != nullptr ? context->GetDimensions() : Rml::Vector2i(0, 0);
				if (x < 0.0F || y < 0.0F || x >= static_cast<float>(size.x) || y >= static_cast<float>(size.y))
					m_phraseDrop(static_cast<uint64_t>(dragged->GetAttribute<int64_t>("phrase", 0)), x, y);
			}
			m_selecting.reset();
			m_selectMoved = false;
			if (m_snapToZero && snapsToZero(m_dragged))
				snapToZero(m_dragged, m_gesture);
			else if (m_snapToZero && !m_bar.empty())
				snapBarToZero(m_bar, m_gesture);
			else
				m_binding.endGesture(m_gesture); // the drag's controls are let go; snapping does it once it answers
			if (!m_dragged.empty() || !m_bar.empty())
			{
				m_dragged.clear();
				m_bar.clear();
				showMarkers();
			}
			if (!m_handle.empty())
			{
				m_handle.clear();
				show();
			}
			if (m_slice >= 0)
			{
				m_slice = -1;
				showMarkers();
			}
			if (m_node >= 0 || m_rectangle)
			{
				m_node = -1;
				m_rectangle = false;
				showEnvelopes();
			}
			return;
		case Rml::EventId::Dblclick:
			if (target != nullptr && m_track != 0)
				doubleClickEnvelope(event, target);
			return;
		case Rml::EventId::Click:
		{
			if (const Rml::Element* menu = m_envelopeMenu.get(); menu != nullptr && event.GetCurrentElement() == menu)
			{
				if (const Rml::Element* item = withAttribute(target, "sampler-action"); item != nullptr)
					menuAction(m_menuEnvelope, item->GetAttribute<Rml::String>("sampler-action", ""));
				return;
			}
			if (target == nullptr || m_track == 0)
				return;
			if (withAttribute(target, "node") != nullptr)
			{
				// A click on one of several selected nodes leaves it alone. RmlUi sends the Click that ends a drag
				// before its Dragend, while the node is still being dragged: that one selects nothing.
				if (m_node < 0)
					pressNode(event, target, true);
				return;
			}
			// An Alt-click in the display adds a manual slice marker there, or takes one away (p. 720).
			if (event.GetParameter<int>("alt_key", 0) != 0 && value("Playback mode") >= 0.5 &&
				std::lround(value("Slice mode")) >= 2 && within(target, find("sampler-display")))
			{
				addOrRemoveSlice(m_pressX);
				return;
			}
			if (target->GetId() == "sampler-import" && m_importSample)
			{
				m_importSample(m_track, m_lock);
			}
			else if (target->GetId() == "sampler-normalize")
			{
				m_binding.send("sampler.normalize", {{"track", m_track}, {"level", m_level}},
					[this, alive = std::weak_ptr<bool>(m_alive), track = m_track](const engine::Result& result)
					{
						if (!alive.expired() && track == m_track)
						{
							if (result.ok())
								showMessage("");
							else
								showError("sampler.normalizeFailed", result.error);
						}
					});
			}
			else if (target->GetId() == "sampler-trim" || target->GetId() == "sampler-full")
			{
				trim(target->GetId() == "sampler-full");
			}
			else if (const Rml::Element* button = withId(target, {"sampler-undo", "sampler-redo"}); button != nullptr)
			{
				// The sampler panel's Undo and Redo (p. 730); the click may be on the button's icon.
				if (!button->HasAttribute("disabled"))
					m_binding.send(
						button->GetId() == "sampler-undo" ? "sampler.undo" : "sampler.redo", {{"track", m_track}});
			}
			else if (target->GetId() == "sampler-midi-reset")
			{
				// All Sound Off and Reset All Controllers on every MIDI channel, straight to the sampler (p. 716).
				Json messages = Json::array();
				for (int channel = 0; channel < 16; ++channel)
					for (const int controller : {120, 121})
						messages.push_back({{"position", 0}, {"bytes", {0xB0 + channel, controller, 0}}});
				m_binding.send("midi.inject",
					{{"channel", m_channel.at("id")}, {"direct", true}, {"messages", std::move(messages)}},
					[this, alive = std::weak_ptr<bool>(m_alive), track = m_track](const engine::Result& result)
					{
						if (!alive.expired() && track == m_track)
						{
							if (result.ok())
								showMessage("");
							else
								showError("sampler.midiResetFailed", result.error);
						}
					});
			}
			else if (const Rml::Element* key = withAttribute(target, "key"); key != nullptr)
			{
				if (const Parameter* root = parameter("Root key"))
					set(root->id, key->GetAttribute<int>("key", 60), 0);
				show();
			}
			else if (!m_selectMoved && withAttribute(target, "marker") == nullptr &&
				withAttribute(target, "bar") == nullptr && within(target, find("sampler-display")))
			{
				// A click in the display, not the end of a drag that selects, takes the range away.
				m_selectedFrom = m_selectedTo = 0.0;
				showMarkers();
			}
			return;
		}
		case Rml::EventId::Change:
		{
			if (!m_showing && target != nullptr && target->HasAttribute("envelope-field"))
			{
				changeNodeField(target->GetAttribute<int>("envelope", 0),
					target->GetAttribute<Rml::String>("envelope-field", "") == "time",
					static_cast<double>(event.GetParameter<float>("value", 0.0F)),
					event.GetParameter<int>("gesture", 0));
				return;
			}
			if (!m_showing && target != nullptr && target->GetId().rfind("sampler-envelope-fixed-", 0) == 0)
			{
				m_fixed.at(static_cast<size_t>(std::clamp(target->GetAttribute<int>("envelope", 0), 0, 2))) =
					event.GetParameter<bool>("value", false);
				return;
			}
			if (!m_showing && target != nullptr && target->GetId().rfind("sampler-envelope-toggle-", 0) == 0)
			{
				showEnvelopes();
				return;
			}
			if (!m_showing && target != nullptr && target->GetId() == "sampler-lock")
			{
				m_lock = event.GetParameter<bool>("value", false);
				saveSettings();
				return;
			}
			if (!m_showing && target != nullptr && target->GetId() == "sampler-read" && m_track != 0)
			{
				// Every automation lane of the track reads, or none does, as the track list's button does (p. 712).
				const bool read = event.GetParameter<bool>("value", false);
				Json commands = Json::array();
				for (const uint64_t lane : m_lanes)
					commands.push_back(
						{{"command", "automationLane.set"}, {"parameters", {{"lane", lane}, {"read", read}}}});
				if (!commands.empty())
					m_binding.send("history.transaction",
						{{"description", m_strings.text("undo.readAutomation")}, {"commands", std::move(commands)}},
						[this, alive = std::weak_ptr<bool>(m_alive), track = m_track](const engine::Result& result)
						{
							if (alive.expired() || track != m_track)
								return;
							if (result.ok())
								showMessage("");
							else
								showError("sampler.readFailed", result.error);
							if (!result.ok())
								show(); // the toggle shows the engine's state again: a refusal brings no project read
						});
				return;
			}
			if (!m_showing && target != nullptr && target->GetId() == "sampler-ab" && m_track != 0)
			{
				m_binding.send("sampler.switchSettings", {{"track", m_track}},
					[this, alive = std::weak_ptr<bool>(m_alive), track = m_track](const engine::Result& result)
					{
						if (alive.expired() || track != m_track)
							return;
						if (result.ok())
							showMessage("");
						else
							showError("sampler.switchFailed", result.error);
						if (!result.ok())
							show(); // the toggle shows the engine's state again
					});
				return;
			}
			if (!m_showing && target != nullptr && target->GetId() == "sampler-zero")
			{
				m_snapToZero = event.GetParameter<bool>("value", false);
				saveSettings();
				return;
			}
			if (!m_showing && target != nullptr && target->GetId() == "sampler-ruler-format")
			{
				const auto format = event.GetParameter<Rml::String>("value", "seconds");
				if (format == m_rulerFormat)
					return;
				m_rulerFormat = format;
				saveSettings();
				showView();
				return;
			}
			if (!m_showing && target != nullptr &&
				(target->GetId() == "sampler-horizontal-zoom" || target->GetId() == "sampler-scroll" ||
					target->GetId() == "sampler-vertical-zoom"))
			{
				zoom(target->GetId(), event.GetParameter<float>("value", 0.0F));
				return;
			}
			if (!m_showing && target != nullptr && target->GetId() == "sampler-level")
			{
				m_level = std::clamp(static_cast<double>(event.GetParameter<float>("value", 0.0F)), -96.0, 0.0);
				saveSettings();
				return;
			}
			const Rml::Element* control = withAttribute(target, "parameter");
			if (m_showing || control == nullptr || control != target)
				return;
			const auto id = static_cast<uint32_t>(control->GetAttribute<int>("parameter", 0));
			double changed = 0.0;
			if (control->GetTagName() == "button")
				changed = event.GetParameter<bool>("value", false) ? 1.0 : 0.0;
			else if (control->GetTagName() == "select")
				changed = std::strtod(event.GetParameter<Rml::String>("value", "0").c_str(), nullptr);
			else
				changed = event.GetParameter<float>("value", 0.0F);
			set(id, changed, control->GetTagName() == "valuefield" ? event.GetParameter<int>("gesture", 0) : 0);
			showMarkers();
			return;
		}
		default:
			break;
		}
		if (event.GetType() != g_fileDropEvent || m_track == 0)
			return;
		// A file dropped on the panel loads into the sampler (p. 710), the first of several.
		std::istringstream lines(event.GetParameter<Rml::String>("files", ""));
		std::string file;
		std::getline(lines, file);
		if (file.empty())
			return;
		load(m_track, file, m_lock);
	}
}
