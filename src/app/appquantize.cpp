// SPDX-License-Identifier: GPL-3.0-or-later
// Quantizing in the app (#132, docs/features/quantize.md, reference manual pp. 367-378): the quantize panel and the
// Edit menu's quantize commands.
#include "app/appui.h"
#include "platform/log.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/Element.h>

#include <algorithm>
#include <array>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::app
{
	using engine::Json;

	namespace
	{
		struct QuantizeCommand
		{
			const char* id;
			const char* command; // the engine's
			const char* step;    // the string-table id of the undo step of several parts' notes
			const char* description;
			const char* keys;
		};

		constexpr std::array<QuantizeCommand, 5> g_quantizeCommands{{
			{"edit.quantize", "quantize.apply", "undo.quantize",
				"Quantizes the starts of the selected MIDI notes or parts, or audio events or parts, to the quantize "
				"grid.",
				"Q"},
			{"edit.resetQuantize", "quantize.reset", "undo.resetQuantize",
				"Puts the selected MIDI notes or parts, or audio events or parts, back to their timing before "
				"quantizing.",
				nullptr},
			{"edit.quantizeLengths", "quantize.lengths", "undo.quantizeLengths",
				"Sets the lengths of the selected MIDI notes or parts to the length quantize value.", nullptr},
			{"edit.quantizeEnds", "quantize.ends", "undo.quantizeEnds",
				"Quantizes the ends of the selected MIDI notes or parts to the quantize grid.", nullptr},
			{"edit.freezeQuantize", "quantize.freeze", "undo.freezeQuantize",
				"Makes the quantized timing of the selected MIDI notes or parts permanent.", nullptr},
		}};
	}

	void AppUi::addQuantize()
	{
		// The quantize panel (pp. 372-378), a window of its own there: the right zone, or a window of its own here.
		m_docking.add({"quantize", "panel.quantize", "project", "right", [this](Rml::Element& element)
			{
				auto panel = std::make_shared<ui::QuantizePanel>(
					m_binding, m_strings, element, ui::QuantizePanel::Layout::Panel,
					[this](const std::string& command)
					{
						ui::Window* window = m_docking.windowOf("quantize");
						m_keys.run(command, Json::object(), window != nullptr ? *window : m_main, nullptr);
					},
					[this](const std::string& command, Json parameters)
					{ quantizeAudioTracks(command, std::move(parameters)); },
					[this](int gesture)
					{
						// Auto Apply: what Quantize takes, a value field's drag as one undo step.
						ui::Window* window = m_docking.windowOf("quantize");
						quantize("quantize.apply", "undo.quantize",
							quantizeTarget(window != nullptr ? *window : m_main, nullptr),
							gesture != 0 ? "quantize auto apply " + std::to_string(gesture) : std::string());
					});
				m_quantizePanel = panel;
				refreshHitpointTracks();
				return panel;
			}});
		m_keys.add(
			{"window.quantizePanel", "Opens the quantize panel.", [this](ui::Window& window, Rml::Element* /*zone*/)
				{
					m_docking.open("quantize");
					// From another window, such as the editor window (#2899), the project window with the panel comes
					// to the front, as open raises a window of the panel's own.
					if (m_docking.windowOf("quantize") == nullptr && window.id() != m_main.id())
						m_shell.raise(m_main.id());
				}});

		for (const QuantizeCommand& each : g_quantizeCommands)
		{
			m_keys.add({each.id, each.description,
				[this, command = std::string(each.command), step = std::string(each.step)](ui::Window& window,
					Rml::Element* zone) { quantize(command, step, quantizeTarget(window, zone)); }});
			// Audio events and parts have starts to quantize, not ends or lengths.
			const bool audio =
				each.command == std::string("quantize.apply") || each.command == std::string("quantize.reset");
			m_keys.enableWhen(each.id,
				[this, audio](ui::Window& window, Rml::Element* zone)
				{
					const QuantizeTarget target = quantizeTarget(window, zone);
					return !target.parts.empty() || (audio && (!target.events.empty() || !target.audioParts.empty()));
				});
			if (each.keys != nullptr)
				m_keys.bind({each.keys, each.id});
		}

		// Create Groove Quantize Preset (pp. 367, 373, 376): a groove of the first part it would quantize that has
		// notes, or of the first selected audio event's hitpoints, which then is the project's quantize settings. It is
		// named after the part or the event's clip, with a number added where a preset has the name, so that it
		// replaces none.
		m_keys.add({"edit.createGrooveQuantize",
			"Makes a groove quantize preset of the selected MIDI part's rhythm, or of the selected audio event's "
			"hitpoints, and quantizes to it.",
			[this](ui::Window& window, Rml::Element* zone)
			{
				const QuantizeTarget target = quantizeTarget(window, zone);
				const uint64_t part = groovePart(target);
				if (part == 0 && target.events.empty())
					return;
				Json parameters = part != 0 ? Json{{"part", part}} : Json{{"event", target.events.front()}};
				// The name quantize.extractGroove would give it, from the project as the project window has it.
				std::string name;
				if (m_eventDisplay)
				{
					const Json& project = m_eventDisplay->project();
					// The object of the list with the id, by reference: the parts have their notes.
					const auto find = [&project](const char* list, uint64_t id) -> const Json*
					{
						if (const auto all = project.find(list); all != project.end())
							for (const Json& each : *all)
								if (each.value("id", uint64_t{0}) == id)
									return &each;
						return nullptr;
					};
					const Json* named = part != 0 ? find("midiParts", part) : nullptr;
					if (part == 0)
						if (const Json* event = find("audioEvents", target.events.front()))
							named = find("clips", event->value("clip", uint64_t{0}));
					if (named != nullptr)
						name = named->value("name", std::string());
				}
				m_binding.send("quantize.presets", Json::object(),
					[this, parameters, name](const engine::Result& presets) mutable
					{
						if (presets.ok() && !name.empty())
						{
							const auto taken = [&presets](const std::string& candidate)
							{
								const Json& list = presets.value.at("presets");
								return std::any_of(list.begin(), list.end(),
									[&candidate](const Json& preset) { return preset.at("name") == candidate; });
							};
							std::string free = name;
							for (int number = 2; taken(free); ++number)
								free = name + " " + std::to_string(number);
							parameters["name"] = free;
						}
						m_binding.send("quantize.extractGroove", parameters,
							[this](const engine::Result& result)
							{
								// Refused, as for an audio event without hitpoints, it is logged as a refused Slice
								// is.
								if (!result.ok())
								{
									logging::warning("Creating a groove quantize preset failed: {}", result.error);
									return;
								}
								m_binding.send("quantize.set",
									{{"preset", result.value.at("preset").at("name").get<std::string>()}});
							});
					});
			}});
		m_keys.enableWhen("edit.createGrooveQuantize",
			[this](ui::Window& window, Rml::Element* zone)
			{
				const QuantizeTarget target = quantizeTarget(window, zone);
				return groovePart(target) != 0 || !target.events.empty();
			});
	}

	uint64_t AppUi::groovePart(const QuantizeTarget& target) const
	{
		const Json none = Json::array();
		const Json* parts = &none;
		if (m_eventDisplay)
			if (const auto found = m_eventDisplay->project().find("midiParts");
				found != m_eventDisplay->project().end())
				parts = &*found;
		for (const auto& [part, notes] : target.parts)
		{
			if (!notes.empty())
				return part; // selected notes
			const auto found = std::find_if(parts->begin(), parts->end(),
				[part = part](const Json& each) { return each.value("id", uint64_t{0}) == part; });
			if (found != parts->end() && !found->value("notes", Json::array()).empty())
				return part;
		}
		return 0;
	}

	AppUi::QuantizeTarget AppUi::quantizeTarget(ui::Window& window, Rml::Element* zone) const
	{
		// A key editor's own zone (#679), its controller lanes' (#2866), the list editor's (#2896), the audio part
		// editor's (#146) and the lower zone's mixer's (#194) count as the zone they lie in: the editor window, the
		// lower zone or an in-place editor. A mixer window's zone is the mixer window's, not the lower zone's, and the
		// one of a mixer in a window of its own has nothing around it, so both stay as they are.
		const auto inEditor = [this](const Rml::Element& element)
		{
			const auto name = element.GetAttribute<Rml::String>("focuszone", "");
			if (name == "mixer")
				return isLowerZoneMixer(element);
			return name.empty() || name == "keyEditor" || name == "controllerLanes" || name == "listEditor" ||
				name == "audioPartEditor";
		};
		while (zone != nullptr && inEditor(*zone))
			zone = zone->GetParentNode();
		// An editor's selected notes, or with selected ones required none, every note of the parts it edits. The audio
		// part editor's parts have no notes: its selected events (#146).
		const auto ofView = [](const Json& view, bool selected)
		{
			QuantizeTarget target;
			if (!view.value("open", false))
				return target;
			if (view.value("content", std::string()) == "audioPart")
			{
				for (const Json& event : view.value("eventSelection", Json::array()))
					target.events.push_back(event.get<uint64_t>());
				return target;
			}
			std::map<uint64_t, std::vector<uint64_t>> notes;
			for (const Json& note : view.value("selection", Json::array()))
				notes[note.at("part").get<uint64_t>()].push_back(note.at("note").get<uint64_t>());
			if (notes.empty() && !selected)
				for (const Json& part : view.value("editable", Json::array()))
					notes[part.get<uint64_t>()];
			target.parts.assign(notes.begin(), notes.end());
			target.lengthQuantize = view.value("lengthQuantize", std::string("link"));
			target.insertVelocity = view.value("insertVelocity", target.insertVelocity);
			return target;
		};
		const auto ofEditor = [this, &ofView](const std::string& editor, bool selected)
		{
			const auto view = m_editorViews.find(editor);
			return view != m_editorViews.end() ? ofView(*view, selected) : QuantizeTarget{};
		};
		// From an in-place editor (#131): its notes, never the project window's selected parts under it.
		if (zone != nullptr && zone->GetAttribute<Rml::String>("focuszone", "") == "inPlace")
		{
			const Json* view =
				m_inPlace ? m_inPlace->view(std::stoull(zone->GetAttribute<Rml::String>("track", "0"))) : nullptr;
			return view != nullptr ? ofView(*view, false) : QuantizeTarget{};
		}
		// From the sample editor's window (its toolbar, p. 367): the event it edits.
		if (m_sampleEditor.window != 0 && window.id() == m_sampleEditor.window)
		{
			QuantizeTarget target;
			if (m_sampleEditor.editor && m_sampleEditor.editor->event() != 0)
				target.events.push_back(m_sampleEditor.editor->event());
			return target;
		}
		// From an editor: its window, or the lower zone while the zone shows the Editor tab. The lower zone's mixer's
		// zone counted as the lower zone above (#194), so a mixer's zone that is left is a mixer window's, which
		// quantizes the project window's selection.
		if (m_editor.window != 0 && window.id() == m_editor.window)
			return ofEditor("window", false);
		if (zone != nullptr && zone->GetAttribute<Rml::String>("focuszone", "") == "lower" &&
			m_docking.showing("editor"))
			return ofEditor("lower", false);
		// From no zone (the quantize panel, Lua, MCP): an open editor's selected notes first, the lower zone's only
		// while its tab shows.
		if (zone == nullptr)
			for (const char* editor : {"window", "lower"})
			{
				if (std::string(editor) == "lower" && !m_docking.showing("editor"))
					continue;
				if (QuantizeTarget target = ofEditor(editor, true); !target.parts.empty() || !target.events.empty())
					return target;
			}
		QuantizeTarget target;
		for (const uint64_t part : selected("midiParts"))
			target.parts.emplace_back(part, std::vector<uint64_t>());
		target.events = selected("audioEvents");
		target.audioParts = selected("audioParts");
		// A selection range with the range selection tool: the audio events on its tracks that it reaches, warp
		// quantized in it (p. 370), so that Reset Quantize and Create Groove Quantize Preset leave the others alone.
		const std::optional<ui::RangeSelection>& range =
			m_eventDisplay ? m_eventDisplay->range() : std::optional<ui::RangeSelection>();
		if (range && range->end > range->start && m_eventDisplay->project().is_object())
		{
			target.events.clear();
			target.audioParts.clear();
			// Where each event plays as the event display shows it (#1672), in seconds.
			const double rate = m_eventDisplay->time().sampleRate;
			const double from = static_cast<double>(range->start) / rate;
			const double to = static_cast<double>(range->end) / rate;
			for (const auto& [id, span] : m_eventDisplay->audioEventSpans())
				if (std::find(range->tracks.begin(), range->tracks.end(), span.track) != range->tracks.end() &&
					span.start < to && span.end > from)
					target.events.push_back(id);
			target.range = std::make_pair(range->start, range->end);
		}
		return target;
	}

	std::optional<std::pair<std::string, std::vector<uint64_t>>> AppUi::audioEditorSelection() const
	{
		for (const char* editor : {"window", "lower"})
		{
			if (std::string(editor) == "lower" && !m_docking.showing("editor"))
				continue;
			const auto found = m_editorViews.find(editor);
			if (found == m_editorViews.end() || !found->value("open", false) ||
				found->value("content", std::string()) != "audioPart")
				continue;
			std::vector<uint64_t> events;
			for (const Json& event : found->value("eventSelection", Json::array()))
				events.push_back(event.get<uint64_t>());
			if (!events.empty())
				return std::make_pair(std::string(editor), std::move(events));
		}
		return std::nullopt;
	}

	void AppUi::followQuantizeSelection()
	{
		// The panel's Hitpoint Tracks and cutting positions follow the audio part editor's selection too, as they do
		// the project window's; only when its selection changed, not for every change of every editor.
		const auto selection = audioEditorSelection();
		if (selection == m_audioEditorSelection)
			return;
		m_audioEditorSelection = selection;
		refreshHitpointTracks();
	}

	std::vector<uint64_t> AppUi::selectedAudioEvents() const
	{
		if (const auto editor = audioEditorSelection())
			return editor->second;
		std::vector<uint64_t> events = selected("audioEvents");
		const std::vector<uint64_t> parts = selected("audioParts");
		if (!m_eventDisplay || parts.empty())
			return events;
		const Json& project = m_eventDisplay->project();
		if (const auto all = project.find("audioEvents"); all != project.end())
			for (const Json& event : *all)
				if (std::find(parts.begin(), parts.end(), event.value("part", uint64_t{0})) != parts.end())
					events.push_back(event.at("id").get<uint64_t>());
		return events;
	}

	void AppUi::refreshHitpointTracks()
	{
		const Json tracks = hitpointTracks();
		if (const std::shared_ptr<ui::QuantizePanel> panel = m_quantizePanel.lock())
			panel->showHitpointTracks(tracks);
		if (const std::shared_ptr<FloatingToolbar> floating = m_floatingToolbar.lock(); floating && floating->quantize)
			floating->quantize->showHitpointTracks(tracks);
	}

	Json AppUi::hitpointTracks() const
	{
		Json tracks = Json::array();
		const std::vector<uint64_t> events = selectedAudioEvents();
		if (!m_eventDisplay || events.empty())
			return tracks;
		// It runs on every selection change and project update while the panel is open: by reference, not through
		// Json::value's copies.
		const Json& project = m_eventDisplay->project();
		const Json none = Json::array();
		const auto list = [&project, &none](const char* key) -> const Json&
		{
			const auto found = project.find(key);
			return found != project.end() ? *found : none;
		};
		const std::set<uint64_t> selection(events.begin(), events.end());
		std::set<uint64_t> withHitpoints; // clips
		for (const Json& clip : list("clips"))
			if (const auto hitpoints = clip.find("hitpoints"); hitpoints != clip.end() && !hitpoints->empty())
				withHitpoints.insert(clip.at("id").get<uint64_t>());
		std::set<uint64_t> found; // tracks
		for (const Json& event : list("audioEvents"))
			if (selection.count(event.at("id").get<uint64_t>()) != 0 &&
				withHitpoints.count(event.at("clip").get<uint64_t>()) != 0)
				found.insert(event.at("track").get<uint64_t>());
		for (const Json& track : list("tracks"))
			if (found.count(track.at("id").get<uint64_t>()) != 0)
				tracks.push_back({{"track", track.at("id")}, {"name", track.value("name", std::string())}});
		return tracks;
	}

	void AppUi::quantizeAudioTracks(const std::string& command, Json parameters)
	{
		const auto editorSelection = audioEditorSelection();
		const std::string editor = editorSelection ? editorSelection->first : std::string();
		const std::vector<uint64_t> parts = editor.empty() ? selected("audioParts") : std::vector<uint64_t>{};
		const std::vector<uint64_t> events = editorSelection ? editorSelection->second : selectedAudioEvents();
		// The cutting positions (p. 378): where Slice would cut the selected events, shown in the project window.
		if (command == "quantize.slicePositions")
		{
			if (!m_eventDisplay)
				return;
			if (events.empty() || parameters.is_null())
			{
				m_eventDisplay->setCuttingPositions({});
				return;
			}
			parameters["events"] = events;
			m_binding.send(command, std::move(parameters),
				[this](const engine::Result& result)
				{
					if (m_eventDisplay)
						m_eventDisplay->setCuttingPositions(result.ok()
								? result.value.at("positions").get<std::vector<int64_t>>()
								: std::vector<int64_t>());
				});
			return;
		}
		if (events.empty())
			return;
		parameters["events"] = events;
		if (command != "quantize.slice")
		{
			m_binding.send(command, std::move(parameters));
			return;
		}
		// Every slice is selected, so that Quantize and Crossfade go on with all of them (p. 371). Selected parts stay
		// selected for the slices in them, which the project window shows only as the parts' waveforms. In an audio
		// part editor, its selection becomes every slice instead.
		m_binding.send(command, std::move(parameters),
			[this, parts, editor](const engine::Result& result)
			{
				if (!result.ok())
				{
					logging::warning("Slicing audio events failed: {}", result.error);
					return;
				}
				std::vector<uint64_t> slices;
				for (const Json& event : result.value.at("events"))
					slices.push_back(event.get<uint64_t>());
				if (!editor.empty())
				{
					m_binding.send("editor.set", {{"editor", editor}, {"eventSelection", slices}});
					return;
				}
				if (!m_eventDisplay)
					return;
				std::vector<uint64_t> selection = parts;
				selection.insert(selection.end(), slices.begin(), slices.end());
				m_eventDisplay->select(std::move(selection));
			});
	}

	void AppUi::quantize(
		const std::string& command, const std::string& step, const QuantizeTarget& target, const std::string& merge)
	{
		const bool audio = (command == "quantize.apply" || command == "quantize.reset") &&
			(!target.events.empty() || !target.audioParts.empty());
		if (target.parts.empty() && !audio)
			return;
		Json extra = Json::object();
		if (command == "quantize.lengths" && !target.lengthQuantize.empty() && target.lengthQuantize != "link")
			extra["length"] = target.lengthQuantize;
		// Whole parts in one command; the notes of several parts as one undo step.
		Json commands = Json::array();
		Json whole = Json::array();
		for (const auto& [part, notes] : target.parts)
		{
			if (notes.empty())
			{
				whole.push_back(part);
				continue;
			}
			Json parameters = extra;
			parameters["part"] = part;
			parameters["notes"] = notes;
			commands.push_back({{"command", command}, {"parameters", std::move(parameters)}});
		}
		if (!whole.empty() || audio)
		{
			Json parameters = extra;
			if (!whole.empty())
				parameters["parts"] = std::move(whole);
			if (audio)
			{
				parameters["events"] = target.events;
				parameters["audioParts"] = target.audioParts;
				if (target.range && command == "quantize.apply")
				{
					parameters["start"] = target.range->first;
					parameters["end"] = target.range->second;
				}
			}
			commands.push_back({{"command", command}, {"parameters", std::move(parameters)}});
		}
		// Refused, as Quantize on a selection range with Warp Quantize off is (#1668), it is logged as a refused
		// Slice is.
		const auto refused = [this, step](const engine::Result& result)
		{
			if (!result.ok())
				logging::warning("{} failed: {}", m_strings.text(step), result.error);
		};
		if (commands.size() == 1 && merge.empty())
			m_binding.send(command, commands[0].at("parameters"), refused);
		else
			m_binding.send("history.transaction",
				{{"description", m_strings.text(step)}, {"commands", std::move(commands)}, {"merge", merge}}, refused);
	}
}
