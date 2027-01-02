// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/infoline.h"
#include "ui/stringtable.h"

#include "engine/midi/chords.h"
#include "engine/midi/harmony.h"
#include "ui/articulationnames.h"
#include "ui/chordassistant.h"
#include "ui/localization.h"
#include "ui/widgetutils.h"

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
#include <cmath>
#include <cstdlib>
#include <exception>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::ui
{
	namespace
	{
		using engine::Json;

		// An audio event's volume, as audioEvent.set takes it.
		constexpr double g_minVolume = -144.0;
		constexpr double g_maxVolume = 6.0;
		// A note's velocities, as the key editor's info line shows and takes them (pp. 1140, 1199, 1259).
		constexpr double g_maxVelocity = 127.0;
		constexpr int g_pitches = 128;

		// Which info line made a document's Articulations menu, so that the one that made it takes it away (#3381).
		int g_infoLineMenus = 0;

		// Each field is a section of the set "infoLine", which the info line's setup pane #info-line-setup shows, hides
		// and orders (p. 1575); a field the selection doesn't have is unavailable.
		const char* const g_rml =
			R"(<span class="info-empty" data-i18n="infoLine.noObject">No Object Selected</span>)"
			R"(<div class="info-field" info-field="name" section="name" label="Name" data-i18n-label="infoLine.name">)"
			R"(<span class="info-label" data-i18n="infoLine.name">Name</span><span class="info-color"/>)"
			R"(<textdisplay class="display" data-i18n-user="" field="name"/></div>)"
			R"(<div class="info-field" info-field="start" section="start" label="Start" data-i18n-label="infoLine.start">)"
			R"(<span class="info-label" data-i18n="infoLine.start">Start</span>)"
			R"(<textdisplay class="display" data-i18n-user="" field="start"/></div>)"
			R"(<div class="info-field" info-field="end" section="end" label="End" data-i18n-label="infoLine.end">)"
			R"(<span class="info-label" data-i18n="infoLine.end">End</span>)"
			R"(<textdisplay class="display" data-i18n-user="" field="end"/></div>)"
			R"(<div class="info-field" info-field="length" section="length" label="Length" )"
			R"(data-i18n-label="infoLine.length">)"
			R"(<span class="info-label" data-i18n="infoLine.length">Length</span>)"
			R"(<textdisplay class="display" data-i18n-user="" field="length"/></div>)"
			// A selection range's top and bottom track (p. 288).
			R"(<div class="info-field" info-field="topTrack" section="topTrack" label="Top Track" )"
			R"(data-i18n-label="infoLine.topTrack">)"
			R"(<span class="info-label" data-i18n="infoLine.topTrack">Top Track</span>)"
			R"(<select field="topTrack" title="Top Track" data-i18n-title="infoLine.topTrack"/></div>)"
			R"(<div class="info-field" info-field="bottomTrack" section="bottomTrack" label="Bottom Track" )"
			R"(data-i18n-label="infoLine.bottomTrack">)"
			R"(<span class="info-label" data-i18n="infoLine.bottomTrack">Bottom Track</span>)"
			R"(<select field="bottomTrack" title="Bottom Track" data-i18n-title="infoLine.bottomTrack"/></div>)"
			// A note's pitch, off velocity and channel, which the info line shows while an in-place editor's
			// selection changed last (p. 1259), as that editor's own info line does (p. 1199).
			R"(<div class="info-field" info-field="pitch" section="pitch" label="Pitch" data-i18n-label="infoLine.pitch">)"
			R"(<span class="info-label" data-i18n="infoLine.pitch">Pitch</span>)"
			R"(<textdisplay class="display" data-i18n-user="" field="pitch"/></div>)"
			R"(<div class="info-field" info-field="volume" section="volume" label="Volume" )"
			R"(data-i18n-label="infoLine.volume">)"
			R"(<span class="info-label" data-i18n="infoLine.volume">Volume</span>)"
			R"(<valuefield field="volume" data-i18n-user="" min="-144" max="6" default="0" step="0.5" decimals="2")"
			R"( unit="dB"/></div>)"
			// An audio event's inverted phase (pp. 72, 276-277, #2178).
			R"(<div class="info-field" info-field="invertPhase" section="invertPhase" label="Invert Phase" )"
			R"(data-i18n-label="infoLine.invertPhase">)"
			R"(<button type="toggle" field="invertPhase" title="Invert Phase" )"
			R"(data-i18n-title="infoLine.invertPhase" data-i18n="infoLine.invertPhase">Invert Phase</button></div>)"
			R"(<div class="info-field" info-field="mute" section="mute" label="Mute" data-i18n-label="infoLine.mute">)"
			R"(<button type="toggle" field="mute" title="Mute" data-i18n-title="infoLine.mute" )"
			R"(data-i18n="infoLine.mute">Mute</button></div>)"
			R"(<div class="info-field" info-field="lock" section="lock" label="Lock" data-i18n-label="infoLine.lock">)"
			R"(<button type="toggle" field="lock" title="Lock" data-i18n-title="infoLine.lock" )"
			R"(data-i18n="infoLine.lock">Lock</button></div>)"
			// An audio event's extension (pp. 703-705, #185).
			R"(<div class="info-field" info-field="extension" section="extension" label="Extension" )"
			R"(data-i18n-label="infoLine.extension">)"
			R"(<span class="info-label" data-i18n="infoLine.extension">Extension</span>)"
			R"(<select field="extension" title="Extension" data-i18n-title="infoLine.extension"/></div>)"
			// A MIDI part's transpose and velocity (p. 1107), added to the track's MIDI modifiers; an audio event's
			// transpose (p. 420, #1555), within the time stretcher's real-time range.
			R"(<div class="info-field" info-field="transpose" section="transpose" label="Transpose" )"
			R"(data-i18n-label="infoLine.transpose">)"
			R"(<span class="info-label" data-i18n="infoLine.transpose">Transpose</span>)"
			R"(<valuefield field="transpose" data-i18n-user="" min="-127" max="127" default="0" step="1" decimals="0"/>)"
			// What the project root key adds (p. 420), in brackets: the engine's rootKeyTranspose.
			R"(<span class="info-root-transpose" data-i18n-user="" field="rootKeyTranspose"/></div>)"
			R"(<div class="info-field" info-field="velocity" section="velocity" label="Velocity" )"
			R"(data-i18n-label="infoLine.velocity">)"
			R"(<span class="info-label" data-i18n="infoLine.velocity">Velocity</span>)"
			R"(<valuefield field="velocity" data-i18n-user="" min="-127" max="127" default="0" step="1" decimals="0"/></div>)"
			R"(<div class="info-field" info-field="releaseVelocity" section="releaseVelocity" label="Off Velocity" )"
			R"(data-i18n-label="infoLine.releaseVelocity">)"
			R"(<span class="info-label" data-i18n="infoLine.releaseVelocity">Off Velocity</span>)"
			R"(<textdisplay class="display" data-i18n-user="" field="releaseVelocity"/></div>)"
			R"(<div class="info-field" info-field="channel" section="channel" label="Channel" )"
			R"(data-i18n-label="infoLine.channel">)"
			R"(<span class="info-label" data-i18n="infoLine.channel">Channel</span>)"
			R"(<textdisplay class="display" data-i18n-user="" field="channel"/></div>)"
			// A note's attributes, which the key editor's info line shows and edits too (#3381, p. 1290): its menu
			// lists the first selected note's track's map's attributes.
			R"(<div class="info-field" info-field="articulations" section="articulations" label="Articulations" )"
			R"(data-i18n-label="keyEditorMenu.articulations">)"
			R"(<span class="info-label" data-i18n="keyEditorMenu.articulations">Articulations</span>)"
			R"(<textdisplay class="display" data-i18n-user="" field="articulations"/>)"
			R"(<button class="articulation-menu" menu="info-line-articulations-menu" )"
			R"(data-i18n-title="keyEditor.attributes" title="Attributes">)"
			R"(<svg class="icon" src="../icons/general-arrow-down.svg"/></button></div>)"
			// A MIDI part's or an audio event's root key and Global Transpose (pp. 417, 421, #168, #1368).
			R"(<div class="info-field" info-field="rootKey" section="rootKey" label="Root Key" )"
			R"(data-i18n-label="infoLine.rootKey">)"
			R"(<span class="info-label" data-i18n="infoLine.rootKey">Root Key</span>)"
			R"(<select field="rootKey" title="Root Key" data-i18n-title="infoLine.rootKey"/></div>)"
			R"(<div class="info-field" info-field="globalTranspose" section="globalTranspose" label="Global Transpose" )"
			R"(data-i18n-label="infoLine.globalTranspose">)"
			R"(<button type="toggle" field="globalTranspose" title="Global Transpose: Follow" )"
			R"(data-i18n-title="infoLine.globalTransposeFollow" data-i18n="infoLine.follow">Follow</button></div>)"
			// A chord event's chord and own voicing, a scale event's root note and type (pp. 1331, 1333).
			R"(<div class="info-field" info-field="chord" section="chord" label="Chord" data-i18n-label="infoLine.chord">)"
			R"(<span class="info-label" data-i18n="infoLine.chord">Chord</span>)"
			R"(<textdisplay class="display" data-i18n-user="" field="chord"/></div>)"
			R"(<div class="info-field" info-field="voicing" section="voicing" label="Voicing" )"
			R"(data-i18n-label="infoLine.voicing">)"
			R"(<span class="info-label" data-i18n="infoLine.voicing">Voicing</span>)"
			R"(<valuefield field="voicing" data-i18n-user="" min="-12" max="12" default="0" step="1" decimals="0"/></div>)"
			R"(<div class="info-field" info-field="scaleRoot" section="scaleRoot" label="Root Note" )"
			R"(data-i18n-label="infoLine.scaleRoot">)"
			R"(<span class="info-label" data-i18n="infoLine.scaleRoot">Root Note</span>)"
			R"(<select field="scaleRoot" title="Root Note" data-i18n-title="infoLine.scaleRoot"/></div>)"
			R"(<div class="info-field" info-field="scaleType" section="scaleType" label="Type" )"
			R"(data-i18n-label="infoLine.scaleType">)"
			R"(<span class="info-label" data-i18n="infoLine.scaleType">Type</span>)"
			R"(<select field="scaleType" title="Type" data-i18n-title="infoLine.scaleType"/></div>)"
			// A selected automation point's value, in its parameter's unit, and Terminator (p. 881).
			R"(<div class="info-field" info-field="value" section="value" label="Value" data-i18n-label="infoLine.value">)"
			R"(<span class="info-label" data-i18n="infoLine.value">Value</span>)"
			R"(<textdisplay class="display" data-i18n-user="" field="value"/></div>)"
			R"(<div class="info-field" info-field="terminator" section="terminator" label="Terminator" )"
			R"(data-i18n-label="infoLine.terminator">)"
			R"(<span class="info-label" data-i18n="infoLine.terminator">Terminator</span>)"
			R"(<button type="toggle" field="terminator" title="Terminator" data-i18n-title="infoLine.terminator" )"
			R"(data-i18n="infoLine.no">No</button></div>)"
			// A selected time signature event's click pattern (pp. 163, 321): a click opens the Click Pattern Editor on
			// the event's own pattern.
			R"(<div class="info-field" info-field="clickPattern" section="clickPattern" label="Pattern" )"
			R"(data-i18n-label="infoLine.clickPattern">)"
			R"(<span class="info-label" data-i18n="infoLine.clickPattern">Pattern</span>)"
			R"(<button field="clickPattern" title="Click Pattern" data-i18n-title="infoLine.clickPatternTip"/></div>)";

		// The transpose a selected event or part can have either way: a MIDI part's -127 to 127, an audio event's
		// -24 to 24, the time stretcher's real-time range (#1555).
		int limitOf(const engine::Json& event)
		{
			return event.at("kind") == "audio" ? 24 : 127;
		}

		void setClass(Rml::Element& element, const char* name, bool set)
		{
			if (element.IsClassSet(name) != set)
				element.SetClass(name, set);
		}

		void setValue(Rml::Element& element, const std::string& value)
		{
			if (element.GetAttribute<Rml::String>("value", "") != value)
				element.SetAttribute("value", value);
		}

		void setText(Rml::Element* element, const char* text)
		{
			if (element != nullptr && element->GetInnerRML() != text)
				element->SetInnerRML(text);
		}

		// The text of a message, encoded for RML, as a label's, a button's or a tooltip's contents.
		void setMessage(Rml::Element* element, const StringTable& strings, const char* id)
		{
			if (element == nullptr)
				return;
			const std::string text = Rml::StringUtilities::EncodeRml(strings.text(id));
			if (element->GetInnerRML() != text)
				element->SetInnerRML(text);
		}

		// A field's label, and its button in the info line's setup pane, from the table (p. 430: Description and
		// Position for markers).
		void setLabel(Rml::Element& root, const StringTable& strings, const std::string& field, const char* id)
		{
			setMessage(root.QuerySelector("[info-field=" + field + "] .info-label"), strings, id);
			if (Rml::ElementDocument* document = root.GetOwnerDocument())
				setMessage(document->QuerySelector("[setup=infoLine] [setup-section=" + field + "]"), strings, id);
		}

		// The swatch before the name (#1316): the event's color, user data, or none for the default color. Only a
		// swatch with a color has the attribute, which the themes select, as the inspector's.
		void setSwatch(Rml::Element& root, const std::string& color)
		{
			Rml::Element* swatch = root.QuerySelector(".info-color");
			if (swatch == nullptr || swatch->GetAttribute<Rml::String>("color", "") == color)
				return;
			if (color.empty())
			{
				swatch->RemoveAttribute("color");
				swatch->RemoveProperty("background-color");
				return;
			}
			swatch->SetAttribute("color", color);
			swatch->SetProperty("background-color", color);
		}

		void setFlag(Rml::Element& element, const char* name, bool set)
		{
			if (set && !element.HasAttribute(name))
				element.SetAttribute(name, "");
			else if (!set && element.HasAttribute(name))
				element.RemoveAttribute(name);
		}

		// The selected arranger events, as cycle markers on the arranger track in timeline order (as project.get lists
		// them), which the info line shows and edits as it does markers (p. 405).
		std::vector<MarkerItem> arrangerEvents(const Json& project, const std::vector<uint64_t>& selection)
		{
			std::vector<MarkerItem> items;
			if (!project.is_object() || !project.contains("arranger"))
				return items;
			const Json& arranger = project.at("arranger");
			const double rate = projectTime(project).sampleRate;
			for (const Json& event : arranger.at("events"))
			{
				const auto id = event.at("id").get<uint64_t>();
				if (std::find(selection.begin(), selection.end(), id) != selection.end())
					items.push_back(
						{id, arranger.at("track").get<uint64_t>(), true, 0, event.at("name").get<std::string>(),
							event.at("start").get<double>() / rate, event.at("endSamples").get<double>() / rate});
			}
			return items;
		}

		// The selected chord or scale events, as position markers on the chord track, which the info line shows and
		// edits the position of as it does markers'.
		std::vector<MarkerItem> chordEvents(const Json& project, const std::vector<uint64_t>& selection)
		{
			std::vector<MarkerItem> items;
			if (!project.is_object() || !project.contains("chords"))
				return items;
			const Json& chords = project.at("chords");
			const double rate = projectTime(project).sampleRate;
			for (const char* kind : {"events", "scales"})
				for (const Json& event : chords.at(kind))
				{
					const auto id = event.at("id").get<uint64_t>();
					const double start = event.at("start").get<double>() / rate;
					if (std::find(selection.begin(), selection.end(), id) != selection.end())
						items.push_back(
							{id, chords.at("track").get<uint64_t>(), false, 0, std::string(), start, start});
				}
			return items;
		}

		// The fields that only chord and scale events have.
		constexpr std::array g_chordFields = {"chord", "voicing", "scaleRoot", "scaleType"};

		// What a field's gesture changes, as EngineBinding::sendStep names it: the info line's step owner, what the
		// field edits (the selected "events" or an in-place editor's "notes") and the field. The steps of the events'
		// fields keep the value that each event they change shows, by its id, with their record (#1471), and so do the
		// steps of the notes' velocity (#1550).
		std::string stepKey(const std::string& owner, const char* edits, const std::string& field)
		{
			return owner + edits + " " + field;
		}

		// The merge key of a field's undo steps: the step key and the selection, by its size and a hash of its ids,
		// so that a gesture that goes on over the field while another selection shows is an undo step for each.
		std::string mergeName(const std::string& key, const std::vector<uint64_t>& ids)
		{
			std::string selection;
			for (const uint64_t id : ids)
				selection += std::to_string(id) + " ";
			return key + " " + std::to_string(ids.size()) + " " + std::to_string(std::hash<std::string>{}(selection));
		}
	}

	InfoLine::InfoLine(EventDisplay& display, EngineBinding& binding, const StringTable& strings, Rml::Element& root)
		: m_display(display), m_binding(binding), m_strings(strings), m_stepOwner(binding.stepOwner("info line")),
		  m_root(root.GetObserverPtr()),
		  // Another project ends the edits in progress without taking them: the ids may be the new project's too.
		  m_reset(binding.on("project.reset",
			  [this](const engine::Event&)
			  {
				  Rml::Context* context = m_root ? m_root->GetContext() : nullptr;
				  Rml::Element* focus = context != nullptr ? context->GetFocusElement() : nullptr;
				  if (focus == nullptr || !m_root->Contains(focus))
					  return;
				  m_dropping = true;
				  focus->Blur();
				  m_dropping = false;
			  })),
		  // The in-place editors' selections (p. 1259): whichever changed last shows its notes.
		  m_editors(binding.on("editor.changed", [this](const engine::Event& event) { followEditor(event.data); }))
	{
		root.SetInnerRML(g_rml);
		localize(root, m_strings); // the fields' labels, tooltips and section names (#52)
		// The Articulations field's pop-up menu (#3381, p. 1290), which the info line makes in its own document as the
		// key editor does, and takes away with it: a floating info line's window (#1322) has no menu of its own, and
		// beside a strip one would be clipped. Its clicks come to the info line's own handler.
		if (Rml::ElementDocument* document = root.GetOwnerDocument())
		{
			// Another info line in the same document made one already, which this one takes over: it is the one the
			// document's field opens. The menu says which info line made it, to be taken away by that one alone.
			Rml::Element* menu = document->GetElementById("info-line-articulations-menu");
			if (menu == nullptr)
			{
				Rml::XMLAttributes attributes;
				attributes["id"] = "info-line-articulations-menu";
				menu = document->AppendChild(Rml::Factory::InstanceElement(document, "menu", "menu", attributes));
			}
			if (menu != nullptr)
			{
				m_articulationMenuMaker = ++g_infoLineMenus;
				menu->SetAttribute("data-made-by", std::to_string(m_articulationMenuMaker));
				m_articulationMenu = menu->GetObserverPtr();
			}
		}
		if (Rml::Element* menu = m_articulationMenu.get())
			menu->AddEventListener(Rml::EventId::Click, this);
		root.AddEventListener(Rml::EventId::Change, this);
		root.AddEventListener(Rml::EventId::Click, this);
		root.AddEventListener(Rml::EventId::Keydown, this, true); // whether Enter comes with Ctrl, before the field
		// A refused edit, such as while the signature track is locked: the fields show what the project has.
		m_clickEditor.onRefusal([this] { syncClickPatternEditor(); });
		show();
	}

	InfoLine::~InfoLine()
	{
		m_clickEditor.close();
		// The menu the info line made for its field goes with it, unless another info line took it over since.
		if (Rml::Element* menu = m_articulationMenu.get())
		{
			menu->RemoveEventListener(Rml::EventId::Click, this);
			if (menu->GetAttribute<Rml::String>("data-made-by", "") == std::to_string(m_articulationMenuMaker))
				if (Rml::Element* parent = menu->GetParentNode())
					parent->RemoveChild(menu);
		}
		if (!m_root)
			return;
		m_root->RemoveEventListener(Rml::EventId::Change, this);
		m_root->RemoveEventListener(Rml::EventId::Click, this);
		m_root->RemoveEventListener(Rml::EventId::Keydown, this, true);
	}

	// An in-place editor's changed view (p. 1259): the one whose selection changed last shows its notes. An empty
	// selection or a closing editor gives the info line back to what was selected before. Its timeFormat too, which
	// the notes' Start, End and Length show in (pp. 1132, 1199).
	void InfoLine::followEditor(const Json& view)
	{
		const std::string name = view.value("editor", std::string());
		if (name.rfind("inPlace:", 0) != 0)
			return;
		const bool leaves = m_showsNotes && m_noteView == name;
		if (!view.value("open", false))
		{
			m_viewSelections.erase(name);
			m_viewFormats.erase(name);
			if (leaves)
			{
				m_showsNotes = false;
				m_notesDirty = true;
			}
			return;
		}
		const std::string format = view.value("timeFormat", std::string("project"));
		const auto lastFormat = m_viewFormats.find(name);
		if (lastFormat == m_viewFormats.end() || lastFormat->second != format)
		{
			m_viewFormats[name] = format;
			if (m_noteView == name)
				m_notesDirty = true;
		}
		const Json selection = view.value("selection", Json::array());
		const auto last = m_viewSelections.find(name);
		if (last != m_viewSelections.end() && last->second == selection)
			return;
		m_viewSelections[name] = selection;
		if (selection.empty())
		{
			if (leaves)
			{
				m_showsNotes = false;
				m_notesDirty = true;
			}
			return;
		}
		m_showsNotes = true;
		m_showsMarkers = false;
		m_showsPoints = false;
		m_showsRange = false;
		m_showsSignatures = false;
		m_noteView = name;
		m_noteSelection = selection;
		m_notesDirty = true;
	}

	void InfoLine::update()
	{
		if (!m_root)
			return;
		// Ctrl+Enter took the value the field had, nothing typed, so it sent no change: that value goes to all selected
		// the same.
		if (m_absoluteTake)
		{
			const auto [field, text] = *m_absoluteTake;
			m_absoluteTake.reset();
			const std::optional<float> number = widgets::parse(text);
			const bool numeric = field == "volume" || field == "transpose" || field == "velocity";
			if (field != "voicing" && shows() && (!numeric || number))
			{
				m_absolute = true;
				if (m_showsRange)
					editRange(field, text);
				else if (m_showsNotes)
					editNotes(field, text, number.value_or(0.0F), 0);
				else if (m_showsMarkers && m_items == Items::Chords)
					editChord(field, text, 0.0F, 0);
				else if (m_showsMarkers)
					editMarkers(field, text);
				else if (m_showsPoints)
					editPoints(field, text);
				else
					edit(field, text, number.value_or(0.0F));
				m_absolute = false;
			}
		}
		const std::vector<uint64_t>& selection = m_display.selection();
		const TimeFormat format = m_display.rulerFormat();
		std::vector<uint64_t> markers = m_markerSource ? m_markerSource() : std::vector<uint64_t>();
		const bool markersChanged = markers != m_markerSelection;
		std::vector<uint64_t> arranger = m_arrangerSource ? m_arrangerSource() : std::vector<uint64_t>();
		const bool arrangerChanged = arranger != m_arrangerSelection;
		std::vector<uint64_t> chords = m_chordSource ? m_chordSource() : std::vector<uint64_t>();
		const bool chordsChanged = chords != m_chordSelection;
		std::vector<int64_t> signatures = m_signatureSource ? m_signatureSource() : std::vector<int64_t>();
		const bool signaturesChanged = signatures != m_signatureSelection;
		const std::map<uint64_t, std::set<uint64_t>>& points = m_display.selectedPoints();
		const bool pointsChanged = points != m_pointSelection;
		const std::optional<RangeSelection>& range = m_display.range();
		const bool rangeChanged = range.has_value() != m_range.has_value() ||
			(range && m_range &&
				(range->start != m_range->start || range->end != m_range->end || range->tracks != m_range->tracks));
		const int userFrames = m_display.time().userFramesPerSecond;
		if ((selection == m_selection && m_display.answers() == m_loads && format == m_format &&
				userFrames == m_userFramesPerSecond && !markersChanged && !arrangerChanged && !chordsChanged &&
				!pointsChanged && !rangeChanged && !signaturesChanged && !m_notesDirty) ||
			!m_root->IsVisible(true)) // hidden: it asks once it shows
			return;
		// Whichever selection changed last shows; a marker clicked on the marker track wins.
		if (selection != m_selection && !selection.empty())
		{
			m_showsMarkers = false;
			m_showsNotes = false;
			m_showsPoints = false;
			m_showsRange = false;
			m_showsSignatures = false;
		}
		// Markers, arranger and chord track events show in the same fields: one of them deselected doesn't end another.
		struct Follow
		{
			Items kind;
			const std::vector<uint64_t>& now;
			const std::vector<uint64_t>& before;
		};
		for (const auto& [kind, items, before] :
			{Follow{Items::Markers, markers, m_markerSelection}, Follow{Items::Arranger, arranger, m_arrangerSelection},
				Follow{Items::Chords, chords, m_chordSelection}})
		{
			if (items == before || (items.empty() && m_items != kind))
				continue;
			// Markers that only went from the selection, such as removed ones, don't bring the info line back to the
			// markers from the event the user selected last.
			const std::vector<uint64_t>& known = before;
			if (!m_showsMarkers && !items.empty() &&
				std::all_of(items.begin(), items.end(),
					[&known](uint64_t id) { return std::find(known.begin(), known.end(), id) != known.end(); }))
				continue;
			m_showsMarkers = !items.empty();
			m_items = kind;
			if (m_showsMarkers)
			{
				m_showsNotes = false;
				m_showsPoints = false;
				m_showsRange = false;
				m_showsSignatures = false;
			}
		}
		if (pointsChanged)
		{
			m_showsPoints = !points.empty();
			if (m_showsPoints)
			{
				m_showsMarkers = false;
				m_showsNotes = false;
				m_showsRange = false;
				m_showsSignatures = false;
			}
		}
		if (rangeChanged)
		{
			m_showsRange = range.has_value();
			if (m_showsRange)
			{
				m_showsMarkers = false;
				m_showsNotes = false;
				m_showsPoints = false;
				m_showsSignatures = false;
			}
		}
		// The time signature events' selection shows when it changed, if it has any: a signature track's events
		// selected deselect the others, so of two changes at once this one is the user's.
		if (signaturesChanged)
		{
			m_showsSignatures = !signatures.empty();
			if (m_showsSignatures)
			{
				m_showsMarkers = false;
				m_showsNotes = false;
				m_showsPoints = false;
				m_showsRange = false;
			}
		}
		m_range = range;
		m_pointSelection = points;
		m_markerSelection = std::move(markers);
		m_arrangerSelection = std::move(arranger);
		m_chordSelection = std::move(chords);
		m_signatureSelection = std::move(signatures);
		m_markers.clear();
		m_selection = selection;
		m_loads = m_display.answers();
		m_format = format;
		m_userFramesPerSecond = userFrames;
		m_notesDirty = false;
		syncClickPatternEditor();
		if (m_showsRange)
		{
			m_events = Json::array(); // asked for again when the events show
			show();
			return;
		}
		if (m_showsNotes)
		{
			m_events = Json::array(); // asked for again when the events show
			m_notes = notesOf(m_noteSelection);
			show();
			return;
		}
		m_notes.clear();
		m_points = m_showsPoints ? pointsOf() : std::vector<Point>();
		if (m_showsPoints)
		{
			m_events = Json::array(); // asked for again when the events show
			show();
			return;
		}
		if (m_showsSignatures)
		{
			m_events = Json::array(); // asked for again when the events show
			show();
			return;
		}
		if (m_showsMarkers && m_items == Items::Arranger)
			m_markers = arrangerEvents(m_display.project(), m_arrangerSelection);
		else if (m_showsMarkers && m_items == Items::Chords)
			m_markers = chordEvents(m_display.project(), m_chordSelection);
		else if (m_showsMarkers)
			for (const MarkerItem& marker :
				readMarkers(m_display.project(), m_display.time().userFramesPerSecond).markers)
				if (std::find(m_markerSelection.begin(), m_markerSelection.end(), marker.id) != m_markerSelection.end())
					m_markers.push_back(marker);
		if (m_showsMarkers)
		{
			m_events = Json::array(); // asked for again when the events show
			show();
			return;
		}
		if (selection.empty())
		{
			m_events = Json::array();
			show();
			return;
		}
		m_binding.send("event.get", {{"events", selection}},
			[this, asked = selection, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || asked != m_selection)
					return;
				m_events = result.ok() ? result.value.at("events") : Json::array();
				// The first one is the one that starts first.
				std::stable_sort(m_events.begin(), m_events.end(),
					[](const Json& a, const Json& b) { return a.at("start") < b.at("start"); });
				show();
			});
	}

	const widgets::Options& rootKeyOptions(bool differ)
	{
		static const widgets::Options keys = {{"", "-"}, {"C", "C"}, {"C#", "C#"}, {"D", "D"}, {"D#", "D#"}, {"E", "E"},
			{"F", "F"}, {"F#", "F#"}, {"G", "G"}, {"G#", "G#"}, {"A", "A"}, {"A#", "A#"}, {"B", "B"}};
		static const widgets::Options differing = [&]
		{
			widgets::Options all = {{g_differentRootKeys, ""}};
			all.insert(all.end(), keys.begin(), keys.end());
			return all;
		}();
		return differ ? differing : keys;
	}

	double InfoLine::volumeOf(uint64_t event) const
	{
		const Json& project = m_display.project();
		if (!project.is_object())
			return 0.0;
		for (const Json& audio : project.at("audioEvents"))
			if (audio.at("id") == event)
				return audio.at("volume").get<double>();
		return 0.0;
	}

	int InfoLine::partValue(const Json& event, const char* key) const
	{
		const Json* item = transposableOf(event);
		return item != nullptr ? item->value(key, 0) : 0;
	}

	std::vector<const engine::Json*> InfoLine::eventsOf(uint64_t part) const
	{
		std::vector<const Json*> events;
		const Json& project = m_display.project();
		if (project.is_object())
			for (const Json& audio : project.at("audioEvents"))
				if (audio.value("part", uint64_t{0}) == part)
					events.push_back(&audio);
		// The first one is the one the user sees first.
		std::stable_sort(events.begin(), events.end(),
			[](const Json* a, const Json* b) { return a->at("position") < b->at("position"); });
		return events;
	}

	const engine::Json* InfoLine::transposableOf(const Json& event) const
	{
		const Json& project = m_display.project();
		const auto kind = event.at("kind").get<std::string>();
		if (kind == "midi")
			return partOf(event.at("id").get<uint64_t>());
		if (kind == "audioPart")
		{
			const std::vector<const Json*> events = eventsOf(event.at("id").get<uint64_t>());
			return events.empty() ? nullptr : events.front();
		}
		if (kind != "audio" || !project.is_object())
			return nullptr;
		for (const Json& audio : project.at("audioEvents"))
			if (audio.at("id") == event.at("id"))
				return &audio;
		return nullptr;
	}

	const engine::Json* InfoLine::partOf(uint64_t part) const
	{
		const Json& project = m_display.project();
		if (!project.is_object())
			return nullptr;
		for (const Json& midi : project.at("midiParts"))
			if (midi.at("id") == part)
				return &midi;
		return nullptr;
	}

	std::string InfoLine::fieldValue(
		const char* edits, const std::string& field, uint64_t item, std::string value) const
	{
		const Json* shown = m_binding.shown(stepKey(m_stepOwner, edits, field), m_display.read());
		const std::string id = std::to_string(item);
		if (shown != nullptr && shown->contains(id))
			return shown->at(id).get<std::string>();
		return value;
	}

	double InfoLine::fieldNumber(const char* edits, const std::string& field, uint64_t item, double value) const
	{
		const std::optional<float> kept = widgets::parse(fieldValue(edits, field, item, std::string()));
		return kept ? static_cast<double>(*kept) : value;
	}

	double InfoLine::gestureBase(int gesture, const std::string& field, uint64_t item, double now)
	{
		if (gesture == 0)
			return now;
		if (m_gestureBases.gesture != gesture || m_gestureBases.field != field)
			m_gestureBases = {gesture, field, {}};
		return m_gestureBases.numbers.emplace(item, now).first->second;
	}

	// The changes that setting the fields sends aren't the user's: with several items selected, the first one's value
	// would reach the others (#1719).
	void InfoLine::show()
	{
		const bool showing = m_showing;
		m_showing = true;
		showFields();
		m_showing = showing;
	}

	void InfoLine::showFields()
	{
		if (!m_root)
			return;
		Rml::Element& root = *m_root.get();
		setClass(root, "markers", m_showsMarkers && m_items == Items::Markers);
		setClass(root, "arranger", m_showsMarkers && m_items == Items::Arranger);
		setClass(root, "chords", m_showsMarkers && m_items == Items::Chords);
		setClass(root, "notes", m_showsNotes);
		setClass(root, "points", m_showsPoints);
		setClass(root, "range", m_showsRange);
		setClass(root, "signatures", m_showsSignatures);
		setSwatch(root, {}); // only events have one
		if (m_showsRange)
		{
			showRange();
			return;
		}
		// The range's fields and labels (showRange) only for a selection range.
		for (const char* field : {"topTrack", "bottomTrack"})
			if (Rml::Element* shown = root.QuerySelector("[info-field=" + std::string(field) + "]"))
				setClass(*shown, "unavailable", true);
		for (const char* field : g_chordFields) // showChord shows what the event has
			if (Rml::Element* shown = root.QuerySelector("[info-field=" + std::string(field) + "]"))
				setClass(*shown, "unavailable", true);
		setLabel(root, m_strings, "start", "infoLine.start");
		setLabel(root, m_strings, "end", "infoLine.end");
		setLabel(root, m_strings, "length", "infoLine.length");
		if (m_showsSignatures)
		{
			showSignatures();
			return;
		}
		if (m_showsPoints)
		{
			showPoints();
			return;
		}
		if (m_showsNotes)
		{
			showNotes();
			return;
		}
		if (m_showsMarkers)
		{
			showMarkers();
			return;
		}
		setClass(root, "empty", m_events.empty());
		setClass(root, "multiple", m_events.size() > 1);
		if (m_events.empty())
			return;
		setLabel(root, m_strings, "name", "infoLine.name");
		setLabel(root, m_strings, "start", "infoLine.start");
		for (const char* field : {"name", "end", "length", "mute", "lock"})
			if (Rml::Element* shown = root.QuerySelector("[info-field=" + std::string(field) + "]"))
				setClass(*shown, "unavailable", false);
		// The notes' fields show only for an in-place editor's selection (p. 1259), the automation points' only for
		// selected points (p. 881).
		for (const char* field :
			{"pitch", "releaseVelocity", "channel", "articulations", "value", "terminator", "clickPattern"})
			if (Rml::Element* shown = root.QuerySelector("[info-field=" + std::string(field) + "]"))
				setClass(*shown, "unavailable", true);
		const Json& first = m_events.front();
		const TimeContext context = m_display.time();
		const double start = first.at("start").get<double>() / context.sampleRate;
		const double end = first.at("end").get<double>() / context.sampleRate;
		const bool audio = first.at("kind") == "audio";
		const bool video = first.at("kind") == "video";
		// Video events have no name of their own and can't be muted (#198).
		for (const char* field : {"name", "mute"})
			if (Rml::Element* shown = root.QuerySelector("[info-field=" + std::string(field) + "]"))
				setClass(*shown, "unavailable", video);
		const std::map<std::string, std::string> texts = {{"name", first.at("name").get<std::string>()},
			{"start", formatTime(m_format, start, context)}, {"end", formatTime(m_format, end, context)},
			{"length", formatLength(m_format, start, end, context)}};
		for (const auto& [field, text] : texts)
			if (Rml::Element* display = root.QuerySelector("textdisplay[field=" + field + "]"))
				setValue(*display, text);
		// Its own color, or else its track's (reference manual p. 114).
		std::string color = first.value("color", Json()).is_string() ? first.at("color").get<std::string>() : "";
		if (color.empty())
			for (const Json& track : m_display.project().value("tracks", Json::array()))
				if (track.value("id", uint64_t{0}) == first.at("track").get<uint64_t>() &&
					track.value("color", Json()).is_string())
					color = track.at("color").get<std::string>();
		setSwatch(root, color);
		if (Rml::Element* volume = root.QuerySelector("[info-field=volume]"))
			setClass(*volume, "unavailable", !audio);
		if (Rml::Element* volume = root.QuerySelector("valuefield[field=volume]"); volume != nullptr && audio)
			setValue(*volume,
				fieldValue("events", "volume", first.at("id").get<uint64_t>(),
					widgets::format(static_cast<float>(volumeOf(first.at("id").get<uint64_t>())))));
		for (const char* field : {"mute", "lock"})
			if (Rml::Element* button = root.QuerySelector("button[field=" + std::string(field) + "]"))
				setFlag(*button, "checked", first.at(field).get<bool>());
		// Only audio events have a phase (pp. 276-277); the field shows the first one's.
		if (Rml::Element* shown = root.QuerySelector("[info-field=invertPhase]"))
			setClass(*shown, "unavailable", !audio);
		if (Rml::Element* button = root.QuerySelector("button[field=invertPhase]"); button != nullptr && audio)
			setFlag(*button, "checked", first.at("invertPhase").get<bool>());
		showExtension(audio ? first.at("id").get<uint64_t>() : 0);
		// A MIDI part's transpose and velocity, an audio event's transpose (#1555).
		const bool midi = first.at("kind") == "midi";
		for (const char* field : {"transpose", "velocity"})
		{
			const bool has = midi || (audio && std::string(field) == "transpose");
			if (Rml::Element* shown = root.QuerySelector("[info-field=" + std::string(field) + "]"))
				setClass(*shown, "unavailable", !has);
			Rml::Element* value = root.QuerySelector("valuefield[field=" + std::string(field) + "]");
			if (value == nullptr || !has)
				continue;
			const std::string limit = std::to_string(limitOf(first));
			for (const auto& [attribute, bound] : {std::pair{"min", "-" + limit}, std::pair{"max", limit}})
				if (value->GetAttribute<Rml::String>(attribute, "") != bound)
					value->SetAttribute(attribute, bound);
			setValue(*value,
				fieldValue("events", field, first.at("id").get<uint64_t>(),
					widgets::format(static_cast<float>(partValue(first, field)))));
		}
		// A MIDI part's or an audio event's root key and Global Transpose (#1368), an audio part's events' (#1555).
		const Json* part = transposableOf(first);
		for (const char* field : {"rootKey", "globalTranspose"})
			if (Rml::Element* shown = root.QuerySelector("[info-field=" + std::string(field) + "]"))
				setClass(*shown, "unavailable", part == nullptr);
		if (part == nullptr)
			return;
		if (Rml::Element* step = root.QuerySelector("[field=rootKeyTranspose]"))
		{
			const int semitones = part->value("rootKeyTranspose", 0);
			const std::string text = semitones == 0
				? std::string()
				: "(" + std::string(semitones > 0 ? "+" : "") + std::to_string(semitones) + ")";
			if (step->GetInnerRML() != text)
				step->SetInnerRML(text);
		}
		// An audio part's events whose root keys or Global Transpose differ show an empty value (#1644).
		const std::vector<const Json*> events =
			first.at("kind") == "audioPart" ? eventsOf(first.at("id").get<uint64_t>()) : std::vector<const Json*>();
		const auto differ = [&events, part](const char* field)
		{
			return std::any_of(events.begin(), events.end(), [&](const Json* event)
				{ return event->value(field, std::string()) != part->value(field, std::string()); });
		};
		if (Rml::Element* key = root.QuerySelector("select[field=rootKey]"))
		{
			const bool different = differ("rootKey");
			widgets::fill(*key, rootKeyOptions(different),
				different ? std::string(g_differentRootKeys) : part->value("rootKey", std::string()));
			widgets::markUserOptions(*key); // the keys' names are the engine's, the entry for none stays audited
		}
		if (Rml::Element* button = root.QuerySelector("button[field=globalTranspose]"))
		{
			const bool different = differ("globalTranspose");
			const bool independent = !different && part->value("globalTranspose", std::string()) == "independent";
			setFlag(*button, "checked", independent);
			// The button reads the value it holds (p. 421): Independent while checked, else Follow, and nothing while
			// the events differ.
			std::string text;
			std::string title =
				m_strings.text(independent ? "infoLine.globalTransposeIndependent" : "infoLine.globalTransposeFollow");
			if (different)
				title = m_strings.text("infoLine.globalTranspose");
			else
				text = Rml::StringUtilities::EncodeRml(
					m_strings.text(independent ? "infoLine.independent" : "infoLine.follow"));
			setText(button, text.c_str());
			if (button->GetAttribute<Rml::String>("title", "") != title)
				button->SetAttribute("title", title);
		}
	}

	// An audio event's extension: No Extension, or one of the installed ones. The extension of the event's track can't
	// be changed for one event (p. 706).
	void InfoLine::showExtension(uint64_t event)
	{
		Rml::Element* root = m_root.get();
		if (Rml::Element* shown = root->QuerySelector("[info-field=extension]"))
			setClass(*shown, "unavailable", event == 0);
		Rml::Element* list = root->QuerySelector("select[field=extension]");
		if (event == 0 || list == nullptr)
			return;
		Json extension;
		bool tracks = false;
		const auto find = [&project = m_display.project()](const char* kind, const Json& id) -> const Json*
		{
			for (const Json& each : project.at(kind))
				if (each.at("id") == id)
					return &each;
			return nullptr;
		};
		if (const Json* audio = find("audioEvents", event))
		{
			if (const Json* clip = find("clips", audio->at("clip")))
				extension = extensionOf(*clip);
			const Json* track = find("tracks", audio->at("track"));
			tracks = track != nullptr && !track->at("extension").is_null() && audio->value("part", uint64_t{0}) == 0;
		}
		// The installed extensions' names are user data, so that No Extension beside them stays audited (#52).
		widgets::fill(*list, m_extensions.options(m_strings, extension),
			extension.is_null() ? std::string() : extension.at("plugin").get<std::string>());
		widgets::markUserOptions(*list);
		setFlag(*list, "disabled", tracks);
	}

	void InfoLine::ProcessEvent(Rml::Event& event)
	{
		const Rml::Element* target = event.GetTargetElement();
		if (event == Rml::EventId::Keydown)
		{
			// Ctrl (Cmd) with Enter in the text field of a display or value field: an absolute take, which the field's
			// change applies, or update when nothing was typed and no change comes.
			const auto key = event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN);
			const auto* input = rmlui_dynamic_cast<const Rml::ElementFormControlInput*>(target);
			const Rml::Element* field = input != nullptr ? input->GetParentNode() : nullptr;
			if ((key == Rml::Input::KI_RETURN || key == Rml::Input::KI_NUMPADENTER) &&
				(event.GetParameter<int>("ctrl_key", 0) != 0 || event.GetParameter<int>("meta_key", 0) != 0) &&
				field != nullptr && field->HasAttribute("field"))
				m_absoluteTake.emplace(field->GetAttribute<Rml::String>("field", ""), input->GetValue());
			return;
		}
		// The pattern field of a selected time signature event opens the Click Pattern Editor (pp. 163, 321).
		if (event == Rml::EventId::Click)
		{
			const Rml::Element* pattern = nullptr;
			if (target != nullptr)
				pattern =
					target->GetTagName() == "button" && target->GetAttribute<Rml::String>("field", "") == "clickPattern"
					? target
					: target->Closest("button[field=clickPattern]");
			if (pattern != nullptr && m_showsSignatures && !m_dropping && !m_showing)
				openClickPattern();
			// The Articulations field's pop-up menu: the attribute chosen, for the notes selected (#3381, p. 1290). The
			// menu opens inside the info line when the button opens it, so its click may come a second time from the
			// info line: it stops here.
			if (target != nullptr && target->GetTagName() == "menuitem" && target->HasAttribute("articulation"))
			{
				chooseAttribute(target->GetAttribute<Rml::String>("articulation", ""));
				event.StopPropagation();
			}
			return;
		}
		// A display's, a value field's or a button's change, not that of the text field inside a display.
		if (target == nullptr || !target->HasAttribute("field") || !shows() || m_dropping || m_showing)
			return;
		const auto field = target->GetAttribute<Rml::String>("field", "");
		if (field == "extension")
		{
			const auto choice = event.GetParameter<Rml::String>("value", "");
			m_showing = true; // what it has until the project says otherwise
			showExtension(m_events.empty() ? 0 : m_events.front().at("id").get<uint64_t>());
			m_showing = false;
			if (m_chooseExtension)
				m_chooseExtension(choice);
			return;
		}
		m_absolute = m_absoluteTake && m_absoluteTake->first == field;
		m_absoluteTake.reset();
		if (m_showsRange)
			editRange(field, event.GetParameter<Rml::String>("value", ""));
		else if (m_showsNotes)
			editNotes(field, event.GetParameter<Rml::String>("value", ""), event.GetParameter<float>("value", 0.0F),
				event.GetParameter<int>("gesture", 0));
		else if (m_showsMarkers && m_items == Items::Chords)
			editChord(field, event.GetParameter<Rml::String>("value", ""), event.GetParameter<float>("value", 0.0F),
				event.GetParameter<int>("gesture", 0));
		else if (m_showsMarkers)
			editMarkers(field, event.GetParameter<Rml::String>("value", ""));
		else if (m_showsPoints)
			editPoints(field, event.GetParameter<Rml::String>("value", ""));
		else if (target->GetTagName() == "button")
			edit(field, {}, event.GetParameter<bool>("value", false) ? 1.0F : 0.0F);
		else
			edit(field, event.GetParameter<Rml::String>("value", ""), event.GetParameter<float>("value", 0.0F),
				event.GetParameter<int>("gesture", 0));
		m_absolute = false;
	}

	// The first selected marker: its description and position, and a cycle marker's end and length.
	void InfoLine::showMarkers()
	{
		Rml::Element& root = *m_root.get();
		// None of them in the display's project: removed, before the marker lines drop them from their selection.
		setClass(root, "empty", m_markers.empty());
		if (m_markers.empty())
		{
			setClass(root, "multiple", false);
			return;
		}
		setClass(root, "multiple", m_markers.size() > 1);
		const MarkerItem& first = m_markers.front();
		const TimeContext context = m_display.time();
		const std::map<std::string, std::string> texts = {{"name", first.name},
			{"start", formatTime(m_format, first.start, context)}, {"end", formatTime(m_format, first.end, context)},
			{"length", formatLength(m_format, first.start, first.end, context)}};
		for (const auto& [field, text] : texts)
			if (Rml::Element* display = root.QuerySelector("textdisplay[field=" + field + "]"))
				setValue(*display, text);
		const bool arranger = m_items == Items::Arranger;
		setLabel(root, m_strings, "name", arranger ? "infoLine.name" : "infoLine.description");
		setLabel(root, m_strings, "start", arranger ? "infoLine.start" : "infoLine.position");
		if (Rml::Element* shown = root.QuerySelector("[info-field=name]"))
			setClass(*shown, "unavailable", m_items == Items::Chords);
		for (const char* field : {"end", "length"})
			if (Rml::Element* shown = root.QuerySelector("[info-field=" + std::string(field) + "]"))
				setClass(*shown, "unavailable", !first.cycle);
		for (const char* field :
			{"volume", "mute", "lock", "invertPhase", "transpose", "velocity", "pitch", "releaseVelocity", "channel",
				"articulations", "rootKey", "globalTranspose", "value", "terminator", "clickPattern", "extension"})
			if (Rml::Element* shown = root.QuerySelector("[info-field=" + std::string(field) + "]"))
				setClass(*shown, "unavailable", true);
		if (m_items == Items::Chords)
			showChord();
	}

	std::pair<Json, bool> InfoLine::chordEvent() const
	{
		const Json& chords = m_display.project().at("chords");
		for (const char* kind : {"events", "scales"})
			for (const Json& event : chords.at(kind))
				if (event.at("id") == m_markers.front().id)
					return {event, std::string(kind) == "scales"};
		return {Json::object(), false};
	}

	void InfoLine::showChord()
	{
		Rml::Element& root = *m_root.get();
		const auto [event, scale] = chordEvent();
		const auto show = [&root](const char* field, const char* tag) -> Rml::Element*
		{
			if (Rml::Element* shown = root.QuerySelector("[info-field=" + std::string(field) + "]"))
				setClass(*shown, "unavailable", false);
			return root.QuerySelector(std::string(tag) + "[field=" + field + "]");
		};
		if (scale)
		{
			const engine::midi::Scale shown =
				engine::midi::parseScale(event.at("scale").get<std::string>()).value_or(engine::midi::Scale());
			widgets::Options roots;
			for (int key = 0; key < 12; ++key)
				roots.emplace_back(std::to_string(key), m_strings.text(chordassistant::noteNameId(key)));
			if (Rml::Element* list = show("scaleRoot", "select"))
				widgets::fill(*list, roots, std::to_string(shown.root));
			widgets::Options types;
			// The scales in use (Musical Scale Setup, p. 1332) and the event's own; the user's have their names.
			const std::string type = engine::midi::scaleTypeName(shown.type);
			std::vector<std::string> names = engine::midi::usedScaleNames();
			if (std::find(names.begin(), names.end(), type) == names.end())
				names.push_back(type);
			const auto id = [](std::string name)
			{
				name[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(name[0])));
				return "midiFunctions.scale" + name;
			};
			for (const std::string& name : names)
				types.emplace_back(name, m_strings.contains(id(name)) ? m_strings.text(id(name)) : name);
			if (Rml::Element* list = show("scaleType", "select"))
			{
				widgets::fill(*list, types, type);
				widgets::markUserOptions(
					list, [this, &id](const std::string& option) { return !m_strings.contains(id(option)); });
			}
			return;
		}
		if (Rml::Element* chord = show("chord", "textdisplay"))
			setValue(*chord, event.value("chord", std::string()));
		if (Rml::Element* voicing = show("voicing", "valuefield"))
		{
			setValue(*voicing,
				fieldValue("chords", "voicing", m_markers.front().id, std::to_string(event.value("voicing", 0))));
			// With Adaptive Voicings only the first chord's voicing can change (p. 1333).
			const Json& chords = m_display.project().at("chords");
			const Json& events = chords.at("events");
			const auto first =
				std::find_if(events.begin(), events.end(), [](const Json& each) { return each.at("chord") != "X"; });
			setFlag(*voicing, "disabled",
				chords.at("adaptiveVoicings").get<bool>() &&
					(first == events.end() || first->at("id") != m_markers.front().id));
		}
	}

	void InfoLine::editChord(const std::string& field, const std::string& text, float number, int gesture)
	{
		if (m_markers.empty())
			return;
		const auto [event, scale] = chordEvent();
		const uint64_t id = m_markers.front().id;
		// Every selected event gets the value, but with Adaptive Voicings only the first chord has a voicing; a new
		// position moves the others by as much.
		Json change = Json::object();
		Json shown = nullptr;
		if (field == "start")
		{
			const ProjectMarkers project = readMarkers(m_display.project(), m_display.time().userFramesPerSecond);
			const auto track = std::find_if(project.tracks.begin(), project.tracks.end(),
				[this](const ProjectMarkers::Track& each) { return each.id == m_markers.front().track; });
			const std::optional<double> start = parseTime(m_format, text, project.time);
			if (!start || track == project.tracks.end())
			{
				show(); // the value that holds
				return;
			}
			change["position"] = project.position(*track, *start);
		}
		else if (field == "chord")
		{
			change["chord"] = text;
		}
		else if (field == "voicing")
		{
			const auto voicing = static_cast<int>(std::lround(number));
			change["voicing"] = voicing;
			shown = {{std::to_string(id), std::to_string(voicing)}};
		}
		else if (scale)
		{
			auto changed =
				engine::midi::parseScale(event.at("scale").get<std::string>()).value_or(engine::midi::Scale());
			if (field == "scaleRoot")
				changed.root = static_cast<int>(std::strtol(text.c_str(), nullptr, 10));
			else
				changed.type = engine::midi::scaleTypeFromName(text).value_or(changed.type);
			change["scale"] = engine::midi::scaleName(changed);
			if (change.at("scale") == event.at("scale"))
				return;
		}
		const Json& chords = m_display.project().at("chords");
		const int64_t from = event.at("position").get<int64_t>();
		int64_t by = change.value("position", from) - from;
		std::vector<Json> selected;
		for (const Json& each : chords.at(scale ? "scales" : "events"))
			if (std::any_of(m_markers.begin(), m_markers.end(),
					[&each](const MarkerItem& marker) { return marker.id == each.at("id"); }) &&
				(field != "voicing" || !chords.at("adaptiveVoicings").get<bool>() || each.at("id") == id))
				selected.push_back(each);
		for (const Json& each : selected)
			by = std::max(by, -each.at("position").get<int64_t>());
		Json changes = Json::array();
		std::vector<uint64_t> ids;
		for (const Json& each : selected)
		{
			Json own = change;
			own["event"] = each.at("id");
			if (change.contains("position"))
				own["position"] = each.at("position").get<int64_t>() + by;
			ids.push_back(each.at("id").get<uint64_t>());
			changes.push_back(std::move(own));
		}
		const std::map<std::string, const char*> labels = {{"start", "undo.field.position"},
			{"chord", "infoLine.chord"}, {"voicing", "infoLine.voicing"}, {"scaleRoot", "infoLine.scaleRoot"},
			{"scaleType", "infoLine.scaleType"}};
		const std::string key = stepKey(m_stepOwner, "chords", field);
		m_binding.sendStep(
			gesture, key,
			m_strings.text(scale ? "undo.changeScaleEvent" : "undo.changeChordEvent",
				{{"field", m_strings.text(labels.at(field))}}),
			Json::array({{{"command", "chord.set"}, {"parameters", {{"events", std::move(changes)}}}}}),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || result.ok())
					return;
				m_loads = 0; // refused, such as a chord that is none: the next update shows the event as it is
				m_display.showRefusal(result.error);
			},
			shown, mergeName(key, ids));
	}

	// As for events: relative to the first marker's value, or with Ctrl+Enter the value typed for every one. A new
	// position keeps a cycle marker's length; end and length change the cycle markers. Arranger events are edited so
	// too, with arranger.set; chord and scale events have editChord.
	void InfoLine::editMarkers(const std::string& field, const std::string& text)
	{
		const ProjectMarkers project = readMarkers(m_display.project(), m_display.time().userFramesPerSecond);
		const bool arranger = m_items == Items::Arranger;
		const char* command = arranger ? "arranger.set" : "marker.set";
		const char* key = arranger ? "event" : "marker";
		const TimeContext& context = project.time;
		const MarkerItem& first = m_markers.front();
		const auto cycle =
			std::find_if(m_markers.begin(), m_markers.end(), [](const MarkerItem& m) { return m.cycle; });
		Json commands = Json::array();
		const auto trackOf = [&project](const MarkerItem& marker)
		{
			return std::find_if(project.tracks.begin(), project.tracks.end(),
				[&marker](const ProjectMarkers::Track& each) { return each.id == marker.track; });
		};
		// A cycle marker's new end, which keeps its start.
		const auto resize = [&commands, &project, &trackOf, command, key](const MarkerItem& marker, double end)
		{
			const auto track = trackOf(marker);
			if (track != project.tracks.end() && marker.cycle && end > marker.start && end != marker.end)
				commands.push_back(
					{{"command", command}, {"parameters", {{key, marker.id}, {"end", project.position(*track, end)}}}});
		};
		if (field == "name")
		{
			// An arranger event keeps its name when the field is left empty, as on the lane and in the chain lists.
			for (const MarkerItem& marker : m_markers)
				if (marker.name != text && !(arranger && text.empty()))
					commands.push_back({{"command", command}, {"parameters", {{key, marker.id}, {"name", text}}}});
		}
		else if (field == "start")
		{
			if (const std::optional<double> typed = parseTime(m_format, text, context))
			{
				// Only the position is sent, so that a cycle marker keeps its length in its track's time base. The
				// markers are in timeline order, so that none of them goes before the start when the first one doesn't.
				for (const MarkerItem& marker : m_markers)
				{
					const double start = m_absolute ? *typed : marker.start + (*typed - first.start);
					if (const auto track = trackOf(marker);
						track != project.tracks.end() && start >= 0.0 && start != marker.start)
						commands.push_back({{"command", command},
							{"parameters", {{key, marker.id}, {"position", project.position(*track, start)}}}});
				}
			}
		}
		else if ((field == "end" || field == "length") && cycle != m_markers.end())
		{
			// How long each cycle marker gets.
			std::optional<double> length;
			if (field == "end")
			{
				if (const std::optional<double> typed = parseTime(m_format, text, context))
					length = *typed - cycle->start;
			}
			else
			{
				length = parseLength(m_format, text, cycle->start, context);
			}
			if (length)
				for (const MarkerItem& marker : m_markers)
				{
					if (!marker.cycle)
						continue;
					if (!m_absolute)
					{
						resize(marker, marker.end + (*length - (cycle->end - cycle->start)));
					}
					else if (field == "end")
					{
						resize(marker, cycle->start + *length);
					}
					else if (const std::optional<double> own = parseLength(m_format, text, marker.start, context))
					{
						// A length in bars and beats isn't the same stretch of seconds at every marker.
						resize(marker, marker.start + *own);
					}
				}
		}
		if (commands.empty())
		{
			show(); // the value that holds
			return;
		}
		const std::map<std::string, std::string> labels = {
			{"name", m_strings.text(arranger ? "common.name" : "undo.field.description")},
			{"start", m_strings.text(arranger ? "common.start" : "undo.field.position")},
			{"end", m_strings.text("undo.field.end")}, {"length", m_strings.text("undo.field.length")}};
		const std::string description =
			m_strings.text(arranger ? "undo.changeArrangerEvent" : "undo.changeMarker", {{"field", labels.at(field)}});
		m_binding.send("history.transaction", {{"description", description}, {"commands", std::move(commands)}});
	}

	// The selection range: its start, end and length, and its top and bottom track among the display's tracks.
	void InfoLine::showRange()
	{
		Rml::Element& root = *m_root.get();
		setClass(root, "empty", !m_range);
		setClass(root, "multiple", false);
		if (!m_range)
			return;
		const RangeSelection& range = *m_range;
		const TimeContext context = m_display.time();
		const double start = static_cast<double>(range.start) / context.sampleRate;
		const double end = static_cast<double>(range.end) / context.sampleRate;
		const std::map<std::string, std::string> texts = {{"start", formatTime(m_format, start, context)},
			{"end", formatTime(m_format, end, context)}, {"length", formatLength(m_format, start, end, context)}};
		for (const auto& [field, text] : texts)
			if (Rml::Element* display = root.QuerySelector("textdisplay[field=" + field + "]"))
				setValue(*display, text);
		setLabel(root, m_strings, "start", "infoLine.rangeStart");
		setLabel(root, m_strings, "end", "infoLine.rangeEnd");
		setLabel(root, m_strings, "length", "infoLine.rangeLength");
		Rml::ElementList fields;
		root.QuerySelectorAll(fields, "[info-field]");
		for (Rml::Element* field : fields)
		{
			const auto name = field->GetAttribute<Rml::String>("info-field", "");
			setClass(*field, "unavailable",
				name != "start" && name != "end" && name != "length" && name != "topTrack" && name != "bottomTrack");
		}
		// The display's tracks by name; the range's top and bottom are the first and last of its tracks among them,
		// as a folded folder's lane stands for the tracks inside it.
		const std::vector<uint64_t> order = m_display.shownTracks();
		const Json& projectTracks = m_display.project().value("tracks", Json::array());
		widgets::Options tracks;
		for (const uint64_t id : order)
			for (const Json& track : projectTracks)
				if (track.value("id", uint64_t{0}) == id)
					tracks.emplace_back(std::to_string(id), track.value("name", std::string()));
		const auto shown = [&order](uint64_t track)
		{ return std::find(order.begin(), order.end(), track) != order.end(); };
		const auto top = std::find_if(range.tracks.begin(), range.tracks.end(), shown);
		const auto bottom = std::find_if(range.tracks.rbegin(), range.tracks.rend(), shown);
		if (Rml::Element* list = root.QuerySelector("select[field=topTrack]"))
		{
			widgets::fill(*list, tracks, top != range.tracks.end() ? std::to_string(*top) : std::string());
			widgets::markUserOptions(*list); // the tracks' names
		}
		if (Rml::Element* list = root.QuerySelector("select[field=bottomTrack]"))
		{
			widgets::fill(*list, tracks, bottom != range.tracks.rend() ? std::to_string(*bottom) : std::string());
			widgets::markUserOptions(*list);
		}
	}

	void InfoLine::editRange(const std::string& field, const std::string& text)
	{
		if (!m_range)
			return;
		const RangeSelection shown = *m_range;
		RangeSelection range = shown;
		const TimeContext context = m_display.time();
		const double rate = context.sampleRate;
		bool changed = false;
		if (field == "start" || field == "end")
		{
			if (const std::optional<double> typed = parseTime(m_format, text, context))
			{
				const int64_t to = positionSamples(*typed, rate);
				const bool start = field == "start";
				if (start ? to <= range.end : to >= range.start)
				{
					(start ? range.start : range.end) = to;
					changed = true;
				}
			}
		}
		else if (field == "length")
		{
			const double start = static_cast<double>(range.start) / rate;
			if (const std::optional<double> length = parseLength(m_format, text, start, context))
			{
				range.end = std::max(range.start, positionSamples(start + *length, rate));
				changed = true;
			}
		}
		else if ((field == "topTrack" || field == "bottomTrack") && !range.tracks.empty())
		{
			// The chosen track becomes the edge: the tracks between it and the edge are taken in or out, as the top
			// and bottom nudges take them one by one (p. 289), never past the other edge.
			const bool top = field == "topTrack";
			const uint64_t chosen = std::strtoull(text.c_str(), nullptr, 10); // 0, no track, for no number
			const std::vector<uint64_t> order = m_display.shownTracks();
			const auto index = [&order](uint64_t track)
			{ return std::find(order.begin(), order.end(), track) - order.begin(); };
			const auto size = static_cast<std::ptrdiff_t>(order.size());
			const auto at = index(chosen);
			const auto edge = index(top ? range.tracks.front() : range.tracks.back());
			const auto other = index(top ? range.tracks.back() : range.tracks.front());
			if (at < size && edge < size && other < size && (top ? at <= other : at >= other))
			{
				const auto inside = std::find(range.tracks.begin(), range.tracks.end(), chosen);
				if (inside != range.tracks.end())
				{
					if (top)
						range.tracks.erase(range.tracks.begin(), inside);
					else
						range.tracks.erase(std::next(inside), range.tracks.end());
				}
				else if (top && at < edge)
				{
					range.tracks.insert(range.tracks.begin(), order.begin() + at, order.begin() + edge);
				}
				else if (!top && at > edge)
				{
					range.tracks.insert(range.tracks.end(), order.begin() + edge + 1, order.begin() + at + 1);
				}
				changed = range.tracks != shown.tracks;
			}
		}
		if (!changed)
		{
			show(); // the range as it is
			return;
		}
		m_display.setRange(std::move(range));
	}

	std::optional<InfoLine::SignatureEvent> InfoLine::firstSignature() const
	{
		const Json& project = m_display.project();
		if (!project.is_object() || m_signatureSelection.empty())
			return std::nullopt;
		const auto metronome = readClickPatterns(project.value("metronome", Json::object()));
		std::optional<SignatureEvent> first;
		for (const Json& change : project.value("signatures", Json::array()))
		{
			const int64_t bar = change.value("bar", int64_t{0});
			if (std::find(m_signatureSelection.begin(), m_signatureSelection.end(), bar) == m_signatureSelection.end())
				continue;
			if (first && first->bar <= bar)
				continue;
			const time::TimeSignature signature{change.value("numerator", 4), change.value("denominator", 4)};
			std::vector<uint8_t> accents = change.value("clickPattern", std::vector<uint8_t>());
			if (accents.empty())
				accents = engine::metronome::patternFor(metronome, signature).accents;
			first = SignatureEvent{bar, signature, std::move(accents)};
		}
		return first;
	}

	// A selected time signature event's signature and the click pattern it clicks (reference manual pp. 163, 321).
	void InfoLine::showSignatures()
	{
		Rml::Element& root = *m_root.get();
		const std::optional<SignatureEvent> first = firstSignature();
		setClass(root, "empty", !first);
		setClass(root, "multiple", m_signatureSelection.size() > 1);
		if (!first)
			return;
		setLabel(root, m_strings, "name", "infoLine.signature");
		setLabel(root, m_strings, "start", "infoLine.bar");
		const std::map<std::string, std::string> texts = {
			{"name", std::to_string(first->signature.numerator) + "/" + std::to_string(first->signature.denominator)},
			{"start", std::to_string(first->bar + 1)}};
		for (const auto& [field, text] : texts)
			if (Rml::Element* display = root.QuerySelector("textdisplay[field=" + field + "]"))
				setValue(*display, text);
		Rml::ElementList fields;
		root.QuerySelectorAll(fields, "[info-field]");
		for (Rml::Element* field : fields)
		{
			const auto name = field->GetAttribute<Rml::String>("info-field", "");
			setClass(*field, "unavailable", name != "name" && name != "start" && name != "clickPattern");
		}
		if (Rml::Element* button = root.QuerySelector("button[field=clickPattern]"))
			setText(button, clickPatternText(first->accents).c_str());
	}

	void InfoLine::openClickPattern()
	{
		if (!m_root || m_root->GetOwnerDocument() == nullptr)
			return;
		const std::optional<SignatureEvent> first = firstSignature();
		if (!first)
			return;
		if (m_clickEditor.isOpen())
			m_clickEditor.close();
		m_clickEditor.open(*m_root->GetOwnerDocument(), first->signature, first->bar,
			std::vector<int>(first->accents.begin(), first->accents.end()));
	}

	void InfoLine::syncClickPatternEditor()
	{
		if (!m_clickEditor.isOpen())
			return;
		const std::optional<SignatureEvent> first = m_showsSignatures ? firstSignature() : std::nullopt;
		// Another event shows, or none: the editor closes, as it does when another signature comes to the cursor
		// (reference manual p. 322).
		if (!first || first->bar != m_clickEditor.bar() || !(first->signature == m_clickEditor.signature()))
		{
			m_clickEditor.close();
			return;
		}
		m_clickEditor.setAccents(std::vector<int>(first->accents.begin(), first->accents.end()));
	}

	std::vector<InfoLine::Point> InfoLine::pointsOf() const
	{
		std::vector<Point> points;
		const Json& project = m_display.project();
		if (!project.is_object())
			return points;
		const TimeContext context = projectTime(project, m_display.time().userFramesPerSecond);
		for (const Json& lane : project.at("automation"))
		{
			const auto selected = m_pointSelection.find(lane.at("id").get<uint64_t>());
			if (selected == m_pointSelection.end())
				continue;
			Point base;
			base.lane = selected->first;
			for (const Json& track : project.at("tracks"))
				if (track.at("id") == lane.at("track"))
					base.linear = track.value("timeBase", std::string("musical")) == "linear";
			if (const Json* targets = m_display.automationTargets(lane.at("track").get<uint64_t>()))
				for (const Json& info : *targets)
					if (info.at("target") == lane.at("target"))
					{
						base.minimum = info.at("minimum").get<double>();
						base.maximum = info.at("maximum").get<double>();
					}
			// The trim curve's, changes of at most the whole range, while the automation track edits that (p. 888).
			base.trim = m_display.editsTrim(base.lane);
			if (base.trim)
			{
				base.maximum -= base.minimum;
				base.minimum = -base.maximum;
			}
			for (const Json& json : lane.value(base.trim ? "trim" : "points", Json::array()))
				if (selected->second.count(json.at("id").get<uint64_t>()) != 0)
				{
					Point point = base;
					point.id = json.at("id").get<uint64_t>();
					point.position = json.at("position").get<int64_t>();
					point.seconds = point.linear ? static_cast<double>(point.position) / context.sampleRate
												 : context.tempo.toSeconds(point.position);
					point.value = json.at("value").get<double>();
					point.terminator = json.value("terminator", false);
					points.push_back(point);
				}
		}
		std::stable_sort(
			points.begin(), points.end(), [](const Point& a, const Point& b) { return a.seconds < b.seconds; });
		return points;
	}

	// The first selected automation point: its position, value and Terminator (p. 881).
	void InfoLine::showPoints()
	{
		Rml::Element& root = *m_root.get();
		// None of them in the display's project: removed, before the display drops them from its selection.
		setClass(root, "empty", m_points.empty());
		setClass(root, "multiple", m_points.size() > 1);
		if (m_points.empty())
			return;
		setLabel(root, m_strings, "start", "infoLine.position");
		const Point& first = m_points.front();
		if (Rml::Element* start = root.QuerySelector("textdisplay[field=start]"))
			setValue(*start, formatTime(m_format, first.seconds, m_display.time()));
		if (Rml::Element* value = root.QuerySelector("textdisplay[field=value]"))
			setValue(*value, widgets::format(static_cast<float>(first.value)));
		if (Rml::Element* button = root.QuerySelector("button[field=terminator]"))
		{
			setFlag(*button, "checked", first.terminator);
			setMessage(button, m_strings, first.terminator ? "infoLine.yes" : "infoLine.no");
		}
		Rml::ElementList fields;
		root.QuerySelectorAll(fields, "[info-field]");
		for (Rml::Element* field : fields)
		{
			const auto name = field->GetAttribute<Rml::String>("info-field", "");
			setClass(*field, "unavailable",
				name != "start" && name != "value" && (name != "terminator" || first.trim)); // a trim curve has no gaps
		}
	}

	// As for events: relative to the first point's position or value, or with Ctrl+Enter the value typed for every one,
	// kept in each parameter's range; Terminator goes to all, which makes the gap after each (p. 881).
	void InfoLine::editPoints(const std::string& field, const std::string& text)
	{
		const TimeContext context = m_display.time();
		const Point& first = m_points.front();
		std::map<uint64_t, Json> changes; // automationPoint.set's points, by lane
		if (field == "start")
		{
			if (const std::optional<double> typed = parseTime(m_format, text, context))
				for (const Point& point : m_points)
				{
					const double to = clampPositionSeconds(
						m_absolute ? *typed : point.seconds + (*typed - first.seconds), context.sampleRate);
					const int64_t position =
						point.linear ? positionSamples(to, context.sampleRate) : context.tempo.toTicks(to);
					if (position != point.position)
						changes[point.lane].push_back({{"id", point.id}, {"position", position}});
				}
		}
		else if (field == "value")
		{
			if (const std::optional<float> typed = widgets::parse(text))
				for (const Point& point : m_points)
				{
					const double value = std::clamp(
						m_absolute ? *typed : point.value + (*typed - first.value), point.minimum, point.maximum);
					if (value != point.value)
						changes[point.lane].push_back({{"id", point.id}, {"value", value}});
				}
		}
		else if (field == "terminator")
		{
			for (const Point& point : m_points)
				if (point.terminator == first.terminator)
					changes[point.lane].push_back({{"id", point.id}, {"terminator", !first.terminator}});
		}
		Json commands = Json::array();
		for (auto& [lane, points] : changes)
			commands.push_back({{"command", "automationPoint.set"},
				{"parameters", {{"lane", lane}, {"points", std::move(points)}, {"trim", m_display.editsTrim(lane)}}}});
		if (commands.empty())
		{
			show(); // the value that holds
			return;
		}
		const std::map<std::string, std::string> labels = {{"start", m_strings.text("undo.field.position")},
			{"value", m_strings.text("undo.field.value")}, {"terminator", m_strings.text("undo.field.terminator")}};
		m_binding.send("history.transaction",
			{{"description", m_strings.text("undo.changeAutomationPoint", {{"field", labels.at(field)}})},
				{"commands", std::move(commands)}});
	}

	TimeFormat InfoLine::noteFormat() const
	{
		const auto found = m_viewFormats.find(m_noteView);
		const Json view = {{"timeFormat", found != m_viewFormats.end() ? found->second : std::string("project")}};
		return editorTimeFormat(view, m_display.project());
	}

	// The first selected note of an in-place editor, as its own info line shows it (pp. 1199, 1259): positions in the
	// editor's ruler time format, the pitch as a name, the velocities 0-127 and the channel 1-16.
	void InfoLine::showNotes()
	{
		Rml::Element& root = *m_root.get();
		// None of them in the project shown: removed, before the editor's selection drops them.
		setClass(root, "empty", m_notes.empty());
		setClass(root, "multiple", m_notes.size() > 1);
		if (m_notes.empty())
			return;
		setLabel(root, m_strings, "name", "infoLine.name"); // the markers may have renamed it
		setLabel(root, m_strings, "start", "infoLine.start");
		const Note& first = m_notes.front();
		const TimeContext context = m_display.time();
		const TimeFormat format = noteFormat();
		const double start = context.tempo.toSeconds(first.start);
		const double end = context.tempo.toSeconds(first.start + first.length);
		const std::map<std::string, std::string> texts = {{"start", formatTime(format, start, context)},
			{"end", formatTime(format, end, context)}, {"length", formatLength(format, start, end, context)},
			{"pitch", engine::midi::pitchName(first.pitch)},
			{"releaseVelocity", std::to_string(std::lround(first.releaseVelocity * g_maxVelocity))},
			{"channel", std::to_string(first.channel + 1)}};
		for (const auto& [field, text] : texts)
			if (Rml::Element* display = root.QuerySelector("textdisplay[field=" + field + "]"))
				setValue(*display, text);
		for (const char* field :
			{"start", "end", "length", "pitch", "velocity", "releaseVelocity", "channel", "articulations"})
			if (Rml::Element* shown = root.QuerySelector("[info-field=" + std::string(field) + "]"))
				setClass(*shown, "unavailable", false);
		// Its attributes, names separated by commas, as the key editor's info line shows them; a warning where one
		// isn't an attribute of its track's map (p. 1291).
		const Json& project = m_display.project();
		const Json* map = project.is_object() ? trackArticulationMap(project, first.track) : nullptr;
		if (Rml::Element* shown = root.QuerySelector("[info-field=articulations]"))
			setClass(*shown, "unknown", unknownArticulations(map, first.articulations, "attribute"));
		if (Rml::Element* display = root.QuerySelector("textdisplay[field=articulations]"))
			setValue(*display, joinNames(first.articulations));
		const std::string items = articulationItems(map, "attribute", first.articulations);
		if (Rml::Element* menu = m_articulationMenu.get(); menu != nullptr && items != m_articulationMenuRml)
		{
			menu->SetInnerRML(items);
			localize(*menu, m_strings);
			m_articulationMenuRml = items;
		}
		for (const char* field : {"name", "volume", "mute", "lock", "invertPhase", "transpose", "rootKey",
				 "globalTranspose", "value", "terminator", "clickPattern", "extension"})
			if (Rml::Element* shown = root.QuerySelector("[info-field=" + std::string(field) + "]"))
				setClass(*shown, "unavailable", true);
		if (Rml::Element* velocity = root.QuerySelector("valuefield[field=velocity]"))
			setValue(*velocity,
				fieldValue("notes", "velocity", first.id,
					widgets::format(static_cast<float>(std::lround(first.velocity * g_maxVelocity)))));
	}

	// The attribute chosen in the Articulations field's pop-up menu (#3381, p. 1290): in place of its group's attribute
	// on every selected note of a track with the first one's map, or gone from them where that note has it, as the key
	// editor's menu does.
	void InfoLine::chooseAttribute(const std::string& name)
	{
		const Json& project = m_display.project();
		if (!project.is_object())
			return;
		// The notes as the project has them now: the ones the info line shows are those of its last update, which an
		// undo or another editor's edit may be ahead of, and the attributes the choice leaves are the project's
		// (#3381).
		const std::vector<Note> selected = notesOf(m_noteSelection);
		if (selected.empty())
			return;
		const Json* map = trackArticulationMap(project, selected.front().track);
		if (map == nullptr)
			return;
		const std::vector<std::string>& first = selected.front().articulations;
		// Where the first note has it, the choice takes it away from them all; else it takes the place of its
		// group's on them, which note.setArticulation does with the map's groups, not with this copy of them.
		const bool on = std::find(first.begin(), first.end(), name) != first.end();
		std::map<uint64_t, std::vector<uint64_t>> parts;
		for (const Note& note : selected)
			if (trackArticulationMap(project, note.track) == map) // not one of a track with another map, or none
				parts[note.part].push_back(note.id);
		if (parts.empty())
			return;
		Json commands = Json::array();
		std::vector<uint64_t> ids;
		ids.reserve(selected.size());
		for (const auto& [part, notes] : parts)
			commands.push_back({{"command", "note.setArticulation"},
				{"parameters", {{"part", part}, {"articulation", name}, {"on", !on}, {"notes", notes}}}});
		for (const Note& note : selected)
			ids.push_back(note.id);
		const std::string key = stepKey(m_stepOwner, "notes", "articulations");
		m_binding.sendStep(
			0, key, m_strings.text("undo.changeNotes"), std::move(commands), {}, Json::object(), mergeName(key, ids));
	}

	// The notes an in-place editor's selection names, from the display's project, by start, then pitch, as the key
	// editor orders them.
	std::vector<InfoLine::Note> InfoLine::notesOf(const Json& selection) const
	{
		std::vector<Note> notes;
		const Json& project = m_display.project();
		if (!project.is_object())
			return notes;
		std::map<uint64_t, const Json*> parts;
		for (const Json& part : project.at("midiParts"))
			parts[part.at("id").get<uint64_t>()] = &part;
		for (const Json& selected : selection)
		{
			const auto part = parts.find(selected.at("part").get<uint64_t>());
			if (part == parts.end())
				continue; // removed, before the editor's selection drops it
			const int64_t start = partStart(*part->second);
			for (const Json& note : part->second->at("notes"))
				if (note.at("id") == selected.at("note"))
					notes.push_back({part->first, part->second->at("track").get<uint64_t>(),
						note.at("id").get<uint64_t>(), start + note.at("position").get<int64_t>(),
						note.at("length").get<int64_t>(), note.at("pitch").get<int>(),
						note.at("velocity").get<double>(), note.at("releaseVelocity").get<double>(),
						note.at("channel").get<int>(), note.value("articulations", std::vector<std::string>())});
		}
		std::stable_sort(notes.begin(), notes.end(),
			[](const Note& a, const Note& b) { return std::tie(a.start, a.pitch) < std::tie(b.start, b.pitch); });
		return notes;
	}

	int64_t InfoLine::partStart(const Json& part) const
	{
		const Json& project = m_display.project();
		const auto position = part.at("position").get<int64_t>();
		if (!project.is_object())
			return position;
		for (const Json& track : project.at("tracks"))
			if (track.at("id") == part.at("track") && track.value("timeBase", std::string("musical")) == "linear")
			{
				// A linear track's part position is in seconds, as the key editor converts it.
				const TimeContext context = projectTime(project, m_display.time().userFramesPerSecond);
				return context.tempo.toTicks(position, context.sampleRate);
			}
		return position;
	}

	// The in-place editor's selected notes, as its own info line edits them (pp. 1140, 1259): relative to the first
	// note's value, or with Ctrl+Enter the value typed for every one; the channel is set for all.
	void InfoLine::editNotes(const std::string& field, const std::string& text, float number, int gesture)
	{
		if (m_notes.empty())
			return;
		const Note& first = m_notes.front();
		const TimeContext context = m_display.time();
		std::optional<int64_t> delta; // what the first note's value changes by
		std::optional<int64_t> typed; // the value typed, which an absolute take gives every note
		if (field == "start" || field == "end")
		{
			const std::optional<double> seconds = parseTime(noteFormat(), text, context);
			if (!seconds)
			{
				show(); // the value that holds
				return;
			}
			typed = context.tempo.toTicks(*seconds);
			delta = *typed - (field == "start" ? first.start : first.start + first.length);
		}
		else if (field == "length")
		{
			const double start = context.tempo.toSeconds(first.start);
			const std::optional<double> seconds = parseLength(noteFormat(), text, start, context);
			if (!seconds)
			{
				show();
				return;
			}
			typed = context.tempo.toTicks(start + *seconds) - first.start;
			delta = *typed - first.length;
		}
		else if (field == "pitch")
		{
			// A number 0-127 or a name such as C3.
			std::optional<int> value;
			try
			{
				value = std::stoi(text);
			}
			catch (const std::exception&)
			{
				for (int pitch = 0; pitch < g_pitches && !value; ++pitch)
					if (engine::midi::pitchName(pitch) == text)
						value = pitch;
			}
			if (!value)
			{
				show();
				return;
			}
			typed = *value;
			delta = *value - first.pitch;
		}
		else if (field == "articulations")
		{
			// The attributes typed replace every selected note's, one list for all (#3381, p. 1290); typed empty,
			// they go.
			typed = 0;
			delta = 0;
		}
		else if (field == "velocity")
		{
			typed = std::lround(number);
			delta = *typed - std::lround(fieldNumber("notes", field, first.id, first.velocity * g_maxVelocity));
		}
		else if (field == "releaseVelocity" || field == "channel")
		{
			try
			{
				typed = std::stoi(text);
			}
			catch (const std::exception&)
			{
				show();
				return;
			}
			if (field == "releaseVelocity")
			{
				delta = *typed - std::lround(first.releaseVelocity * g_maxVelocity);
			}
			else
			{
				delta = 0; // the channel is set for all, not moved
			}
		}
		else
		{
			return;
		}
		if (!typed || !delta)
		{
			return; // a field the notes don't have
		}
		// Each note's part's start, for the positions that note.set takes relative to it.
		std::map<uint64_t, int64_t> starts;
		for (const Note& note : m_notes)
			if (starts.count(note.part) == 0)
				if (const Json* part = partOf(note.part))
					starts[note.part] = partStart(*part);
		std::map<uint64_t, Json> changes;
		Json shown = Json::object(); // what the velocity field shows for each note changed
		for (const Note& note : m_notes)
		{
			const auto start = starts.find(note.part);
			if (start == starts.end())
				continue;
			Json change = Json::object();
			change["id"] = note.id;
			if (field == "start")
			{
				const int64_t to = m_absolute ? *typed : note.start + *delta;
				change["position"] = std::max<int64_t>(to, 0) - start->second;
			}
			else if (field == "end")
			{
				const int64_t to = m_absolute ? *typed : note.start + note.length + *delta;
				change["length"] = std::max<int64_t>(to - note.start, 1);
			}
			else if (field == "length")
			{
				change["length"] = std::max<int64_t>(m_absolute ? *typed : note.length + *delta, 1);
			}
			else if (field == "pitch")
			{
				change["pitch"] = std::clamp<int64_t>(m_absolute ? *typed : note.pitch + *delta, 0, g_pitches - 1);
			}
			else if (field == "velocity" || field == "releaseVelocity")
			{
				// Each note's velocity from what the field would show for it while the project is behind (#1632).
				const double base = field == "velocity"
					? fieldNumber("notes", field, note.id, note.velocity * g_maxVelocity) / g_maxVelocity
					: note.releaseVelocity;
				const double value = m_absolute ? (static_cast<double>(*typed) / g_maxVelocity)
												: base + (static_cast<double>(*delta) / g_maxVelocity);
				change[field] = std::clamp(value, 0.0, 1.0);
				if (field == "velocity")
					shown[std::to_string(note.id)] =
						widgets::format(static_cast<float>(std::lround(change[field].get<double>() * g_maxVelocity)));
			}
			else if (field == "channel")
			{
				change["channel"] = std::clamp<int64_t>(*typed - 1, 0, 15);
			}
			else if (field == "articulations")
			{
				change["articulations"] = splitNames(text);
			}
			changes[note.part].push_back(std::move(change));
		}
		Json commands = Json::array();
		for (auto& [part, notes] : changes)
			commands.push_back({{"command", "note.set"}, {"parameters", {{"part", part}, {"notes", notes}}}});
		if (commands.empty())
		{
			show(); // the value that holds
			return;
		}
		const std::map<std::string, const char*> labelIds = {{"releaseVelocity", "undo.field.offVelocity"},
			{"velocity", "undo.field.velocity"}, {"pitch", "undo.field.pitch"}, {"channel", "undo.field.channel"},
			{"articulations", "keyEditorMenu.articulations"}};
		const char* labelId = labelIds.count(field) != 0 ? labelIds.at(field) : nullptr;
		std::string label = labelId != nullptr ? m_strings.text(labelId) : field;
		label.front() = static_cast<char>(std::toupper(static_cast<unsigned char>(label.front())));
		// A drag, wheel turns or a held arrow key on the velocity: one undo step for each selection, as for the events.
		std::vector<uint64_t> ids;
		ids.reserve(m_notes.size());
		for (const Note& note : m_notes)
			ids.push_back(note.id);
		const std::string key = stepKey(m_stepOwner, "notes", field);
		m_binding.sendStep(
			gesture, key, m_strings.text("undo.changeControl", {{"field", label}}), std::move(commands),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && !result.ok())
					m_loads = 0; // refused: the next update shows the notes as they are again
			},
			shown, mergeName(key, ids));
	}

	void InfoLine::edit(const std::string& field, const std::string& text, float number, int gesture)
	{
		const TimeContext context = m_display.time();
		const double rate = context.sampleRate;
		const Json& first = m_events.front();
		std::vector<uint64_t> ids;
		for (const Json& event : m_events)
			ids.push_back(event.at("id").get<uint64_t>());
		const auto seconds = [rate](const Json& event, const char* key) { return event.at(key).get<double>() / rate; };
		Json commands = Json::array();
		Json shown = Json::object(); // what the volume, transpose and velocity fields show for each event changed

		// Start, end and length: where each event's start or end goes, as event.move or event.resize takes it; ticks
		// in bars and beats, exact on musical tracks.
		const auto shift = [this, &context, rate](const Json& event, const char* key, double to)
		{
			if (m_format == TimeFormat::BarsBeats)
				return Json{{"ticks",
					context.tempo.toTicks(clampPositionSeconds(to, rate)) -
						event.at(std::string(key) + "Ticks").get<int64_t>()}};
			return Json{{"delta", positionSamples(to, rate) - event.at(key).get<int64_t>()}};
		};
		std::function<std::optional<double>(const Json&)> target; // where the edge goes, in seconds
		const char* edge = "end";
		if (field == "start" || field == "end")
		{
			const std::optional<double> typed = parseTime(m_format, text, context);
			target = [typed](const Json&) { return typed; };
			edge = field == "start" ? "start" : "end";
		}
		else if (field == "length")
		{
			target = [this, &text, &context, &seconds](const Json& event) -> std::optional<double>
			{
				const double start = seconds(event, "start");
				const std::optional<double> length = parseLength(m_format, text, start, context);
				return length ? std::optional<double>(start + *length) : std::nullopt;
			};
		}
		if (target)
		{
			const auto command = [edge](Json parameters, Json events)
			{
				parameters["events"] = std::move(events);
				if (std::string(edge) == "start")
					return Json{{"command", "event.move"}, {"parameters", std::move(parameters)}};
				parameters["edge"] = "end";
				return Json{{"command", "event.resize"}, {"parameters", std::move(parameters)}};
			};
			if (m_absolute)
			{
				for (const Json& event : m_events)
					if (const std::optional<double> to = target(event))
						commands.push_back(command(shift(event, edge, *to), Json::array({event.at("id")})));
			}
			else if (const std::optional<double> to = target(first))
			{
				commands.push_back(command(shift(first, edge, *to), ids));
			}
		}
		else if (field == "name")
		{
			// Audio events too (#1313): an empty name gives them their clip's again. Video events have no name (#198).
			const std::vector<uint64_t> named = m_display.withoutVideo(ids);
			if (!named.empty())
				commands.push_back({{"command", "event.set"}, {"parameters", {{"events", named}, {"name", text}}}});
		}
		else if (field == "volume")
		{
			// Each event's volume from what the field would show for it while the project is behind (#1632), where
			// the gesture started.
			const auto base = [this, gesture](uint64_t id)
			{ return gestureBase(gesture, "volume", id, fieldNumber("events", "volume", id, volumeOf(id))); };
			const double change = number - base(first.at("id").get<uint64_t>());
			for (const Json& event : m_events)
				if (event.at("kind") == "audio")
				{
					const uint64_t id = event.at("id").get<uint64_t>();
					const double volume = std::clamp(m_absolute ? number : base(id) + change, g_minVolume, g_maxVolume);
					commands.push_back(
						{{"command", "audioEvent.set"}, {"parameters", {{"event", id}, {"volume", volume}}}});
					shown[std::to_string(id)] = widgets::format(static_cast<float>(volume));
				}
		}
		else if (field == "transpose" || field == "velocity")
		{
			// Relative to the first one's value, or with Ctrl+Enter the same for all: a MIDI part's from -127 to 127,
			// an audio event's transpose from -24 to 24 (#1555).
			const auto typed = static_cast<int>(std::lround(number));
			// Each one's value from what the field would show for it while the project is behind (#1632).
			const auto shownOf = [this, &field](const Json& event)
			{
				return static_cast<int>(std::lround(fieldNumber("events", field, event.at("id").get<uint64_t>(),
					static_cast<double>(partValue(event, field.c_str())))));
			};
			// From where the gesture started, so that one held at its limit keeps its distance to the others.
			const auto baseOf = [this, &field, gesture, &shownOf](const Json& event)
			{
				return static_cast<int>(
					gestureBase(gesture, field, event.at("id").get<uint64_t>(), static_cast<double>(shownOf(event))));
			};
			const int change = typed - baseOf(first);
			for (const Json& event : m_events)
			{
				const bool midi = event.at("kind") == "midi";
				if (!midi && (event.at("kind") != "audio" || field != "transpose"))
					continue;
				const uint64_t id = event.at("id").get<uint64_t>();
				const int own = shownOf(event);
				const int limit = limitOf(event);
				const int value = std::clamp(m_absolute ? typed : baseOf(event) + change, -limit, limit);
				// During a gesture the project may not have its earlier steps yet: a drag back to where it
				// started still sends that value.
				if (value != own || gesture != 0)
					commands.push_back({{"command", midi ? "midiPart.set" : "audioEvent.set"},
						{"parameters", {{midi ? "part" : "event", id}, {field, value}}}});
				shown[std::to_string(id)] = widgets::format(static_cast<float>(value));
			}
		}
		else if (field == "rootKey" && text == g_differentRootKeys)
		{
			// The events' root keys differ, as shown: nothing chosen.
		}
		else if (field == "rootKey" || field == "globalTranspose")
		{
			const std::string value =
				field == "rootKey" ? text : std::string(number != 0.0F ? "independent" : "follow");
			for (const Json& event : m_events)
			{
				const bool midi = event.at("kind") == "midi";
				const auto id = event.at("id").get<uint64_t>();
				if (event.at("kind") == "audioPart")
				{
					// An audio part has no root key of its own: its events get it (#1555).
					for (const Json* audio : eventsOf(id))
						if (audio->value(field, std::string()) != value)
							commands.push_back({{"command", "audioEvent.set"},
								{"parameters", {{"event", audio->at("id")}, {field, value}}}});
				}
				else if (const Json* item = transposableOf(event);
					item != nullptr && item->value(field, std::string()) != value)
				{
					commands.push_back({{"command", midi ? "midiPart.set" : "audioEvent.set"},
						{"parameters", {{midi ? "part" : "event", id}, {field, value}}}});
				}
			}
		}
		else if (field == "mute" || field == "lock" || field == "invertPhase")
		{
			// Invert Phase inverts the audio events among them; a part or a MIDI part has no phase (pp. 276-277).
			// Video events can be locked, but can't be muted or inverted in phase (#198).
			const std::vector<uint64_t> events = field == "lock" ? ids : m_display.withoutVideo(ids);
			if (!events.empty())
				commands.push_back(
					{{"command", "event.set"}, {"parameters", {{"events", events}, {field, number != 0.0F}}}});
		}
		if (commands.empty())
		{
			show(); // the value that holds
			return;
		}
		const std::map<std::string, const char*> labelIds = {{"rootKey", "undo.field.rootKey"},
			{"globalTranspose", "undo.field.globalTranspose"}, {"invertPhase", "undo.field.invertPhase"},
			{"start", "undo.field.start"}, {"end", "undo.field.end"}, {"length", "undo.field.length"},
			{"name", "undo.field.name"}, {"volume", "undo.field.volume"}, {"transpose", "undo.field.transpose"},
			{"velocity", "undo.field.velocity"}, {"mute", "undo.field.mute"}, {"lock", "undo.field.lock"}};
		const char* labelId = labelIds.count(field) != 0 ? labelIds.at(field) : nullptr;
		std::string label = labelId != nullptr ? m_strings.text(labelId) : field;
		label.front() = static_cast<char>(std::toupper(static_cast<unsigned char>(label.front())));
		// A drag, wheel turns or a held arrow key on the volume: one undo step, for each selection of its own, also
		// when another one shows during the gesture (mergeName).
		const std::string key = stepKey(m_stepOwner, "events", field);
		m_binding.sendStep(
			gesture, key, m_strings.text("undo.changeControl", {{"field", label}}), std::move(commands),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && !result.ok())
					m_loads = 0; // refused: the next update shows the events as they are again
			},
			shown, mergeName(key, ids));
	}
}
