// SPDX-License-Identifier: GPL-3.0-or-later
// The MIDI menu in the app (#133, docs/features/midi-functions.md, reference manual pp. 1118-1131): MIDI > Functions
// on an editor's selected notes or the project window's selected MIDI parts, as quantizing takes them, Bounce MIDI, and
// the dialogs of Transpose Setup, Merge MIDI in Loop, Dissolve Part, Velocity, Delete Notes and Restrict Polyphony, and
// the rule editor and project input transformer (#178), and the key editor's key commands that transpose and delete its
// selected notes (#679).
#include "app/appui.h"
#include "engine/media/backup.h"

#include "engine/midi/articulationmaps.h"
#include "engine/midi/quantize.h"
#include "engine/midi/quantizesettings.h"
#include "engine/time/signaturemap.h"
#include "engine/time/tempomap.h"
#include "platform/log.h"
#include "ui/articulationnames.h"
#include "ui/audioparteditor.h"
#include "ui/keyeditor.h"
#include "ui/listeditor.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::app
{
	using engine::Json;

	namespace
	{
		struct MidiFunction
		{
			const char* id;
			const char* command; // the engine's
			const char* mode;    // midi.deleteOverlaps' mode, or null
			bool notes;          // takes the selected notes
			const char* description;
		};

		constexpr std::array<MidiFunction, 16> g_midiFunctions{{
			{"midi.functionsLegato", "midi.legato", nullptr, true,
				"Extends the selected MIDI notes or parts' notes to the next notes, by Legato Overlap "
				"(editing.legatoOverlap), or to the next selected notes with editing.legatoBetweenSelected."},
			{"midi.functionsFixedLengths", "midi.fixLengths", nullptr, true,
				"Sets the length of the selected MIDI notes or parts' notes to the length quantize value."},
			{"midi.functionsFixedVelocity", "midi.fixVelocities", nullptr, true,
				"Sets the velocity of the selected MIDI notes or parts' notes to the editor's insert velocity."},
			{"midi.functionsPedalsToNoteLength", "midi.pedalToNoteLength", nullptr, true,
				"Lengthens the selected MIDI notes or parts' notes to where the sustain pedal is released."},
			{"midi.functionsDeleteOverlapsMono", "midi.deleteOverlaps", "mono", true,
				"Shortens the selected MIDI notes or parts' notes that overlap notes of the same pitch."},
			{"midi.functionsDeleteOverlapsPoly", "midi.deleteOverlaps", "poly", true,
				"Shortens the selected MIDI notes or parts' notes that overlap any note."},
			{"midi.functionsDeleteDoubles", "midi.deleteDoubles", nullptr, true,
				"Deletes the doubles among the selected MIDI notes or parts' notes."},
			{"midi.functionsDeleteControllers", "midi.deleteControllers", nullptr, false,
				"Deletes the controllers of the selected MIDI parts."},
			{"midi.functionsDeleteContinuousControllers", "midi.deleteContinuousControllers", nullptr, false,
				"Deletes the continuous controllers of the selected MIDI parts."},
			{"midi.functionsThinOut", "midi.thinOut", nullptr, false,
				"Thins out the controller data of the selected MIDI parts."},
			{"midi.functionsExtractAutomation", "midi.extractAutomation", nullptr, false,
				"Moves the continuous controllers of the selected MIDI parts into automation lanes of their tracks."},
			{"midi.functionsReverse", "midi.reverse", nullptr, true,
				"Reverses the playback order of the selected MIDI notes or parts' events."},
			{"midi.functionsMirror", "midi.invert", nullptr, true,
				"Mirrors the selected MIDI notes or parts' events in time."},
			{"midi.functionsStrum", "midi.strum", nullptr, true,
				"Spreads the notes of each chord of the selected MIDI notes or parts in time, so that a block chord "
				"sounds strummed, by the settings editing.strumSpacing, editing.strumDirection and "
				"editing.strumRandom."},
			{"midi.functionsStretch", "midi.stretch", nullptr, true,
				"Stretches the selected MIDI notes, or the selected parts' notes and controllers, as a whole from "
				"their start, by the settings editing.stretchFactor and editing.stretchCurve (accelerando or "
				"ritardando)."},
			// O-Note Conversion (#882, p. 1240), in the MIDI menu itself.
			{"midi.convertONotes", "midi.oNoteConversion", nullptr, true,
				"Gives the selected MIDI notes or parts' notes their drum sounds' O-notes as pitches."},
		}};

		// The functions that take user settings: the setting, the parameter it gives and whether it is in ticks of
		// 480 to a quarter note.
		struct SettingParameter
		{
			const char* command;
			const char* setting;
			const char* parameter;
			bool ticks;
		};

		constexpr std::array<SettingParameter, 5> g_settingParameters{{
			{"midi.strum", "editing.strumSpacing", "spacing", true},
			{"midi.strum", "editing.strumDirection", "direction", false},
			{"midi.strum", "editing.strumRandom", "random", false},
			{"midi.stretch", "editing.stretchFactor", "factor", false},
			{"midi.stretch", "editing.stretchCurve", "curve", false},
		}};

		// Ids as a dialog's attribute: "1,2,3".
		std::string listOf(const std::vector<uint64_t>& ids)
		{
			std::string text;
			for (const uint64_t id : ids)
				text.append(text.empty() ? "" : ",").append(std::to_string(id));
			return text;
		}
	}

	std::vector<uint64_t> AppUi::midiTargetParts(ui::Window& window, Rml::Element* zone) const
	{
		std::vector<uint64_t> parts;
		for (const auto& [part, notes] : quantizeTarget(window, zone).parts)
			parts.push_back(part);
		return parts;
	}

	void AppUi::openArticulationMaps(ui::Window& window, uint64_t track)
	{
		const Json project = m_eventDisplay ? m_eventDisplay->project() : Json();
		std::map<uint64_t, std::string> types;
		if (project.is_object())
			for (const Json& each : project.value("tracks", Json::array()))
				types[each.at("id").get<uint64_t>()] = each.value("type", std::string());
		// From the editor window (#2899) for the track it edits, not one selected in the project window.
		if (track == 0 && window.id() == m_editor.window)
		{
			const auto view = m_editorViews.find("window");
			const uint64_t active = view != m_editorViews.end() ? view->value("activeTrack", uint64_t{0}) : 0;
			if (types[active] == "midi" || types[active] == "instrument")
				track = active;
		}
		else if (track == 0)
		{
			for (const uint64_t selected : m_trackList ? m_trackList->selection() : std::vector<uint64_t>())
				if (types[selected] == "midi" || types[selected] == "instrument")
				{
					track = selected;
					break;
				}
		}
		std::vector<std::pair<std::string, std::string>> attributes;
		if (track != 0)
			attributes.emplace_back("track", std::to_string(track));
		const bool reused = m_articulationMaps.get() != nullptr && m_articulationMaps->GetParentNode() != nullptr;
		Rml::ElementDocument& document = openOnce(window, "articulation-maps.rml", m_articulationMaps, attributes);
		// Open already: now the setup of this track, whose map its Lua selects (#1265), or of none, which hides Assign
		// to Track as a fresh one does (#1354). For the same track it keeps the map shown.
		const std::string attribute = track != 0 ? std::to_string(track) : std::string();
		if (reused && document.GetAttribute<Rml::String>("track", "") != attribute)
		{
			if (track != 0)
				document.SetAttribute("track", attribute);
			else
				document.RemoveAttribute("track");
			document.DispatchEvent("trackchange", Rml::Dictionary());
		}
	}

	void AppUi::showArticulationMapError(const engine::Result& result)
	{
		Rml::Element* document = m_articulationMaps.get();
		Rml::Element* message = document != nullptr && document->GetParentNode() != nullptr
			? document->GetElementById("articulation-maps-message")
			: nullptr;
		if (!result.ok() && message != nullptr)
			message->SetInnerRML(
				R"(<span data-i18n-user="">)" + Rml::StringUtilities::EncodeRml(result.error) + "</span>");
	}

	void AppUi::addMidiFunctions()
	{
		// The parameters of a function on what quantizing takes: the parts, and their selected notes if any.
		const auto targetOf = [this](ui::Window& window, Rml::Element* zone, bool notes)
		{
			const QuantizeTarget target = quantizeTarget(window, zone);
			std::vector<uint64_t> parts;
			std::vector<uint64_t> selected;
			for (const auto& [part, partNotes] : target.parts)
			{
				parts.push_back(part);
				selected.insert(selected.end(), partNotes.begin(), partNotes.end());
			}
			Json parameters = {{"parts", parts}};
			if (notes && !selected.empty())
				parameters["notes"] = selected;
			return std::make_pair(target, parameters);
		};
		const auto hasTarget = [this](ui::Window& window, Rml::Element* zone)
		{ return !midiTargetParts(window, zone).empty(); };

		for (const MidiFunction& each : g_midiFunctions)
		{
			m_keys.add({each.id, each.description, [this, each, targetOf](ui::Window& window, Rml::Element* zone)
				{
					auto [target, parameters] = targetOf(window, zone, each.notes);
					if (target.parts.empty())
						return;
					const std::string command = each.command;
					if (each.mode != nullptr)
						parameters["mode"] = each.mode;
					if (command == "midi.fixVelocities")
						parameters["velocity"] = target.insertVelocity;
					if (std::any_of(g_settingParameters.begin(), g_settingParameters.end(),
							[&command](const SettingParameter& entry) { return command == entry.command; }))
					{
						m_binding.send("settings.list", Json::object(),
							[this, command, parameters = parameters](const engine::Result& result) mutable
							{
								if (!result.ok())
									return;
								for (const Json& setting : result.value.at("settings"))
									for (const SettingParameter& entry : g_settingParameters)
										if (command == entry.command && setting.at("key") == entry.setting)
											parameters[entry.parameter] = entry.ticks
												? Json(setting.at("value").get<int64_t>() *
													  (time::g_ticksPerQuarter / 480))
												: setting.at("value");
								m_binding.send(command, parameters);
							});
						return;
					}
					if (command == "midi.legato")
					{
						// Legato Overlap, whose ticks are 480 to a quarter note, and Legato Mode (p. 1599).
						m_binding.send("settings.get", {{"key", "editing.legatoOverlap"}},
							[this, parameters = parameters](const engine::Result& result) mutable
							{
								if (!result.ok())
									return;
								parameters["overlap"] =
									result.value.at("value").get<int64_t>() * (time::g_ticksPerQuarter / 480);
								m_binding.send("settings.get", {{"key", "editing.legatoBetweenSelected"}},
									[this, parameters = std::move(parameters)](const engine::Result& mode) mutable
									{
										if (!mode.ok())
											return;
										parameters["betweenSelected"] = mode.value.at("value").get<bool>();
										m_binding.send("midi.legato", parameters);
									});
							});
						return;
					}
					if (command == "midi.fixLengths")
					{
						// The editor's length quantize, or the quantize grid when it is linked to it, as in the
						// project window.
						const std::optional<engine::midi::NoteValue> length =
							engine::midi::noteValueFromString(target.lengthQuantize);
						if (length.has_value())
						{
							parameters["length"] = length->ticks();
							m_binding.send(command, parameters);
							return;
						}
						m_binding.send("quantize.get", Json::object(),
							[this, parameters = parameters](const engine::Result& result) mutable
							{
								if (!result.ok())
									return;
								// The grid's step with its tuplets, as Edit > Quantize Lengths takes it; swing and
								// grooves, which change from step to step, don't count.
								engine::midi::QuantizeSettings settings =
									engine::midi::quantizeSettingsFromJson(result.value.at("settings"));
								settings.groove.reset();
								const engine::midi::QuantizeGrid grid(settings, time::SignatureMap());
								parameters["length"] = std::max<int64_t>(1, std::llround(grid.step()));
								m_binding.send("midi.fixLengths", parameters);
							});
						return;
					}
					m_binding.send(command, parameters);
				}});
			m_keys.enableWhen(each.id, hasTarget);
		}

		// The functions with a dialog get what they work on as the document's attributes, and the engine's ticks per
		// tick of 480 to a quarter note, the unit the dialogs show. One dialog at a time: its Lua's state is global.
		const auto openFunction = [this](ui::Window& window, const std::string& function, const Json& parameters)
		{
			std::vector<std::pair<std::string, std::string>> attributes = {
				{"function", function}, {"tickScale", std::to_string(time::g_ticksPerQuarter / 480)}};
			for (const char* key : {"parts", "notes"})
				if (parameters.contains(key))
					attributes.emplace_back(key, listOf(parameters.at(key).get<std::vector<uint64_t>>()));
			if (parameters.contains("destination"))
				attributes.emplace_back("destination", std::to_string(parameters.at("destination").get<uint64_t>()));
			openOnce(window, "midi-function.rml", m_midiFunction, attributes);
		};
		m_keys.add({"midi.transposeSetup", "Opens the Transpose Setup dialog for the selected MIDI notes or parts.",
			[openFunction, targetOf](ui::Window& window, Rml::Element* zone)
			{
				const auto [target, parameters] = targetOf(window, zone, true);
				if (!target.parts.empty())
					openFunction(window, "transpose", parameters);
			}});
		m_keys.enableWhen("midi.transposeSetup", hasTarget);
		m_keys.add({"midi.functionsRestrictPolyphony",
			"Opens the Restrict Polyphony dialog for the selected MIDI notes or parts.",
			[openFunction, targetOf](ui::Window& window, Rml::Element* zone)
			{
				const auto [target, parameters] = targetOf(window, zone, true);
				if (!target.parts.empty())
					openFunction(window, "restrictPolyphony", parameters);
			}});
		m_keys.enableWhen("midi.functionsRestrictPolyphony", hasTarget);
		m_keys.add({"midi.functionsVelocity", "Opens the Velocity dialog for the selected MIDI notes or parts.",
			[openFunction, targetOf](ui::Window& window, Rml::Element* zone)
			{
				const auto [target, parameters] = targetOf(window, zone, true);
				if (!target.parts.empty())
					openFunction(window, "velocity", parameters);
			}});
		m_keys.enableWhen("midi.functionsVelocity", hasTarget);
		m_keys.add({"midi.functionsDeleteNotes", "Opens the Delete Notes dialog for the selected MIDI notes or parts.",
			[openFunction, targetOf](ui::Window& window, Rml::Element* zone)
			{
				const auto [target, parameters] = targetOf(window, zone, true);
				if (!target.parts.empty())
					openFunction(window, "deleteNotes", parameters);
			}});
		m_keys.enableWhen("midi.functionsDeleteNotes", hasTarget);

		// The rule editor (#178, pp. 1405-1423) on what the functions take, and the project input transformer
		// (pp. 1392-1404), one document (docs/features/midi-rules.md).
		m_keys.add({"midi.ruleEditor", "Opens the rule editor for the selected MIDI notes or parts.",
			[this, targetOf](ui::Window& window, Rml::Element* zone)
			{
				const auto [target, parameters] = targetOf(window, zone, true);
				if (target.parts.empty())
					return;
				std::vector<std::pair<std::string, std::string>> attributes;
				for (const char* key : {"parts", "notes"})
					if (parameters.contains(key))
						attributes.emplace_back(key, listOf(parameters.at(key).get<std::vector<uint64_t>>()));
				openOnce(window, "rule-editor.rml", m_ruleEditor, attributes);
			}});
		m_keys.enableWhen("midi.ruleEditor", hasTarget);
		// The articulation map setup (#175, pp. 1264-1283, docs/features/articulation-maps.md), and the file dialogs of
		// its Import Map and Export Map.
		m_keys.add({"midi.articulationMapSetup",
			"Opens the articulation map setup, for the selected MIDI or instrument track if there is one, or in the "
			"editor window the track it edits.",
			[this](ui::Window& window, Rml::Element* /*zone*/) { openArticulationMaps(window, 0); }});
		// The symbols an articulation may show in place of its name (#3381, p. 1277), which the setup offers for an
		// articulation whose display is Symbol: the engine's ids, each with the readable name of its string id.
		m_lua.addFunction("ui.articulationSymbols",
			[this](const Json& /*parameters*/)
			{
				Json symbols = Json::array();
				for (const std::string& id : engine::midi::articulationSymbols())
					symbols.push_back(
						{{"id", id}, {"name", m_strings.text(std::string("articulationMaps.symbol.") + id)}});
				return Json{{"symbols", std::move(symbols)}};
			});
		// What an articulation shows in place of its name (#3381, pp. 1269, 1277), which the setup draws as the
		// editors' lanes and menus do: its own text, one of the artwork's symbols or its name (ui::shownArticulation).
		// The playback techniques an articulation can name as what it means (#3381, p. 1277), which the setup
		// offers where one is chosen: the engine's ids, each with the readable name of its string id.
		m_lua.addFunction("ui.articulationTechniques",
			[this](const Json& /*parameters*/)
			{
				Json techniques = Json::array();
				for (const std::string& id : engine::midi::articulationTechniques())
					techniques.push_back(
						{{"id", id}, {"name", m_strings.text(std::string("articulationMaps.technique.") + id)}});
				return Json{{"techniques", std::move(techniques)}};
			});
		m_lua.addFunction("ui.articulationShown", [](const Json& parameters)
			{ return Json{{"shown", ui::shownArticulation(parameters.at("articulation"))}}; });
		m_lua.addFunction("ui.importArticulationMap",
			[this](const Json& /*parameters*/)
			{
				ui::FileDialog dialog;
				dialog.title = m_strings.text("fileDialog.importArticulationMap");
				dialog.filters = {fileFilter("fileDialog.articulationMaps", "articulationmap"), allFilesFilter()};
				dialog.parent = callingWindow().id();
				m_shell.showFileDialog(dialog,
					[this](const ui::FileDialogResult& result)
					{
						if (!result.error.empty())
							logging::warning("The file dialog failed: {}", result.error);
						if (result.files.empty())
							return;
						// The setup shows the imported map as it follows articulationMap.added, and why an import
						// failed in its message.
						m_binding.send("articulationMap.import", {{"path", result.files.front().u8string()}},
							[this](const engine::Result& imported) { showArticulationMapError(imported); });
					});
				return Json::object();
			});
		// Export Map of the articulation map setup (#3381, p. 1267): the OS's save dialog for each map that the setup's
		// list selects, maps {map, name}, each offering its name as the file name, or that of the one map when the list
		// selects only it, one dialog after the other. A dialog the user cancels ends the export.
		m_lua.addFunction("ui.exportArticulationMap",
			[this](const Json& parameters)
			{
				// The maps to save; the dialog of the next one, which the callback of the one before keeps alive.
				struct Exporting
				{
					std::vector<std::pair<uint64_t, std::string>> maps;
					size_t index = 0;
					std::function<void()> show;
				};
				auto exporting = std::make_shared<Exporting>();
				if (const auto found = parameters.find("maps"); found != parameters.end() && found->is_array())
					for (const Json& each : *found)
						exporting->maps.emplace_back(
							each.value("map", uint64_t{0}), each.value("name", std::string("Map")));
				else
					exporting->maps.emplace_back(
						parameters.value("map", uint64_t{0}), parameters.value("name", std::string("Map")));
				const ui::WindowId parent = callingWindow().id();
				exporting->show = [this, parent, weak = std::weak_ptr<Exporting>(exporting)]()
				{
					const std::shared_ptr<Exporting> state = weak.lock();
					if (state == nullptr || state->index >= state->maps.size())
						return;
					ui::FileDialog dialog;
					dialog.kind = ui::FileDialogKind::Save;
					dialog.title = m_strings.text("fileDialog.exportArticulationMap");
					dialog.filters = {fileFilter("fileDialog.articulationMaps", "articulationmap")};
					dialog.location = std::filesystem::u8path(
						engine::safeFileName(state->maps[state->index].second) + ".articulationmap");
					dialog.parent = parent;
					chooseProjectFile(dialog,
						[this, state](std::filesystem::path file)
						{
							if (file.extension() != ".articulationmap")
								file += ".articulationmap";
							m_binding.send("articulationMap.export",
								{{"map", state->maps[state->index].first}, {"path", file.u8string()}},
								[this](const engine::Result& exported) { showArticulationMapError(exported); });
							++state->index;
							state->show();
						});
				};
				exporting->show();
				return Json::object();
			});
		// The MIDI SysEx Editor's Import and Export (p. 1258, docs/features/list-editor.md): the OS's file dialog for
		// a .syx file, then the editor's document (resources/ui/sysex-editor.rml) in the calling window gets it in its
		// attribute file and the event sysexopen or sysexsave, and reads or writes it.
		m_lua.addFunction("ui.chooseSysexFile",
			[this](const Json& parameters)
			{
				const bool save = parameters.is_object() && parameters.value("save", false);
				ui::FileDialog dialog;
				dialog.kind = save ? ui::FileDialogKind::Save : ui::FileDialogKind::Open;
				dialog.title = m_strings.text(save ? "fileDialog.exportSysex" : "fileDialog.importSysex");
				dialog.filters = {fileFilter("fileDialog.sysexFiles", "syx")};
				if (save)
					dialog.location = "SysEx.syx";
				else
					dialog.filters.push_back(allFilesFilter());
				chooseDocumentFile(std::move(dialog), "sysex-editor", save ? "sysexsave" : "sysexopen");
				return Json::object();
			});
		// The generic remote's Import and Export (p. 1092, docs/features/generic-remote.md): the same for the studio
		// setup dialog, with the events remotesetupopen and remotesetupsave.
		m_lua.addFunction("ui.chooseRemoteSetup",
			[this](const Json& parameters)
			{
				const bool save = parameters.is_object() && parameters.value("save", false);
				ui::FileDialog dialog;
				dialog.kind = save ? ui::FileDialogKind::Save : ui::FileDialogKind::Open;
				dialog.title = m_strings.text(save ? "fileDialog.exportRemoteSetup" : "fileDialog.importRemoteSetup");
				dialog.filters = {fileFilter("fileDialog.remoteSetups", "xml")};
				if (save)
					dialog.location = "Generic Remote.xml";
				else
					dialog.filters.push_back(allFilesFilter());
				chooseDocumentFile(
					std::move(dialog), "studio-setup-document", save ? "remotesetupsave" : "remotesetupopen");
				return Json::object();
			});
		// The MIDI device manager's Export Setup and Import Setup (pp. 1110, 1115, docs/features/midi-devices.md): the
		// OS's file dialog, then midiDevice.export, or the Import MIDI Devices dialog with the file's devices.
		m_keys.add({"midiDevice.exportSetup",
			"Exports the installed MIDI devices into a MIDI device setup file that the user chooses.",
			[this](ui::Window& window, Rml::Element* /*zone*/)
			{
				ui::FileDialog dialog;
				dialog.kind = ui::FileDialogKind::Save;
				dialog.title = m_strings.text("fileDialog.exportSetup");
				dialog.filters = {fileFilter("fileDialog.midiDeviceSetups", "xml")};
				dialog.location = "MIDI Devices.xml";
				dialog.parent = window.id();
				m_shell.showFileDialog(dialog,
					[this, id = window.id()](const ui::FileDialogResult& result)
					{
						if (!result.error.empty())
							logging::warning("The file dialog failed: {}", result.error);
						if (result.files.empty())
							return;
						std::filesystem::path file = result.files.front();
						if (file.extension().empty())
							file += ".xml";
						// Why it failed goes into the manager's message if it is open, else into a notice.
						m_binding.send("midiDevice.export", {{"path", file.u8string()}},
							[this, id](const engine::Result& exported)
							{
								if (exported.ok())
									return;
								logging::warning("Export Setup: {}", exported.error);
								Rml::Element* document = m_midiDevices.get();
								Rml::Element* message = document != nullptr && document->GetParentNode() != nullptr
									? document->GetElementById("midi-devices-message")
									: nullptr;
								if (message != nullptr)
									message->SetInnerRML(Rml::StringUtilities::EncodeRml(exported.error));
								else
									m_files.showNotice(id, "notices.exportSetup", exported.error);
							});
					});
			}});
		m_keys.add({"midiDevice.importSetup",
			"Imports the MIDI devices that the user chooses from a MIDI device setup file that the user chooses.",
			[this](ui::Window& window, Rml::Element* /*zone*/)
			{
				ui::FileDialog dialog;
				dialog.title = m_strings.text("fileDialog.importSetup");
				dialog.filters = {fileFilter("fileDialog.midiDeviceSetups", "xml"), allFilesFilter()};
				dialog.parent = window.id();
				m_shell.showFileDialog(dialog,
					[this, id = window.id()](const ui::FileDialogResult& result)
					{
						if (!result.error.empty())
							logging::warning("The file dialog failed: {}", result.error);
						ui::Window* found = m_shell.find(id);
						if (!result.files.empty() && found != nullptr)
							openDialog(*found, "import-midi-devices.rml", {{"path", result.files.front().u8string()}});
					});
			}});
		// The manager's Open Device (p. 1115): the device's panels in a window of their own, showing the panel
		// that panel names when it does.
		m_lua.addFunction("ui.openDevicePanel",
			[this](const Json& parameters)
			{
				const auto device = parameters.is_object() ? parameters.find("device") : parameters.end();
				const auto panel = parameters.is_object() ? parameters.find("panel") : parameters.end();
				if (device == parameters.end() || !device->is_string() ||
					(panel != parameters.end() && !panel->is_string()))
					throw std::invalid_argument(
						"ui.openDevicePanel needs a table with a device, its name, and optionally a panel");
				const std::string chosen = panel != parameters.end() ? panel->get<std::string>() : std::string();
				m_shell.post([this, name = device->get<std::string>(), chosen] { openDevicePanel(name, chosen); });
				return Json::object();
			});
		// The device panel's Edit Panel (MIDI Devices pp. 10-12): one panel of the device in the Edit Panel window.
		// The Edit Panel window's Import Bitmap (MIDI Devices p. 12, docs/features/midi-devices.md): the OS's file
		// dialog for a picture, then the window's document (resources/ui/midi-panel-editor.rml, whose body is
		// midi-panel-editor-document) gets it in its attribute file and the event bitmapchosen, imports it with
		// midiDevice.importBitmap and shows it as the panel's background.
		m_lua.addFunction("ui.choosePanelBitmap",
			[this](const Json& /*parameters*/)
			{
				ui::FileDialog dialog;
				dialog.title = m_strings.text("panelEditor.importBitmap");
				dialog.filters = {{"Pictures", "png;bmp"}, {"All files", "*"}};
				chooseDocumentFile(std::move(dialog), "midi-panel-editor-document", "bitmapchosen");
				return Json::object();
			});
		m_lua.addFunction("ui.openPanelEditor",
			[this](const Json& parameters)
			{
				const auto device = parameters.is_object() ? parameters.find("device") : parameters.end();
				const auto panel = parameters.is_object() ? parameters.find("panel") : parameters.end();
				if (device == parameters.end() || !device->is_string() || panel == parameters.end() ||
					!panel->is_string())
					throw std::invalid_argument(
						"ui.openPanelEditor needs a table with a device and a panel, their names");
				openDialog(callingWindow(), "midi-panel-editor.rml",
					{{"device", device->get<std::string>()}, {"panel", panel->get<std::string>()}});
				return Json::object();
			});
		// The device panel's Edit Device (MIDI Devices pp. 7-9): the device's nodes and parameters.
		m_lua.addFunction("ui.openDeviceStructure",
			[this](const Json& parameters)
			{
				const auto device = parameters.is_object() ? parameters.find("device") : parameters.end();
				if (device == parameters.end() || !device->is_string())
					throw std::invalid_argument("ui.openDeviceStructure needs a table with a device, its name");
				openDialog(callingWindow(), "midi-device-structure.rml", {{"device", device->get<std::string>()}});
				return Json::object();
			});
		m_keys.add({"project.inputTransformer",
			"Opens the project input transformer, which changes what MIDI input plays on the tracks that use it.",
			[this](ui::Window& window, Rml::Element* /*zone*/)
			{ openOnce(window, "rule-editor.rml", m_ruleEditor, {{"target", "project"}}); }});
		// MIDI Controller Setup (#737, pp. 1165, 1302): Controller Lane Setup's Set up Available Controllers and the
		// Note Expression section's Show Additional Functions open it.
		m_keys.add({"midi.controllerSetup",
			"Opens the MIDI Controller Setup dialog, which hides MIDI controllers from the controller lane menus and "
			"the Note Expression section's Input (the user setting ui.hiddenControllers).",
			[this](ui::Window& window, Rml::Element* /*zone*/) { openDialog(window, "midi-controller-setup.rml"); }});
		// MIDI > CC Automation Setup (reference manual pp. 1183-1185, #2542).
		m_keys.add({"midi.ccAutomationSetup",
			"Opens the CC Automation Setup dialog, which sets where MIDI controller data goes while a track records "
			"and writes automation and how a controller's part and automation track data combine on playback.",
			[this](ui::Window& window, Rml::Element* /*zone*/) { openDialog(window, "cc-automation-setup.rml"); }});

		// Merge MIDI in Loop (pp. 1119-1120): onto the first selected MIDI or instrument track, or a new one.
		m_keys.add({"midi.mergeInLoop",
			"Opens the MIDI Merge Options dialog, which merges the MIDI events between the locators into new parts.",
			[this, openFunction](ui::Window& window, Rml::Element* /*zone*/)
			{
				Json parameters = Json::object();
				const Json project = m_eventDisplay ? m_eventDisplay->project() : Json();
				std::map<uint64_t, std::string> types;
				if (project.is_object())
					for (const Json& track : project.value("tracks", Json::array()))
						types[track.at("id").get<uint64_t>()] = track.value("type", std::string());
				for (const uint64_t track : m_trackList ? m_trackList->selection() : std::vector<uint64_t>())
					if (types[track] == "midi" || types[track] == "instrument")
					{
						parameters["destination"] = track;
						break;
					}
				openFunction(window, "merge", parameters);
			}});

		// Dissolve Part (pp. 1121-1122) and Bounce MIDI (p. 1123) of the project window's selected MIDI parts.
		const auto hasParts = [this](ui::Window& /*window*/, Rml::Element* /*zone*/)
		{ return !selected("midiParts").empty(); };
		m_keys.add({"midi.dissolvePart", "Opens the Dissolve Part dialog for the selected MIDI parts.",
			[this, openFunction](ui::Window& window, Rml::Element* /*zone*/)
			{
				const std::vector<uint64_t> parts = selected("midiParts");
				if (!parts.empty())
					openFunction(window, "dissolve", {{"parts", parts}});
			}});
		m_keys.enableWhen("midi.dissolvePart", hasParts);
		m_keys.add({"midi.bounceMidi",
			"Combines the selected MIDI parts of each track into one part with the root key and Global Transpose "
			"setting they share, or else the project's, and those whose transpose, velocity, root key or Global "
			"Transpose setting the notes can't hold into one for each.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/)
			{
				// The engine bounces the parts of one track; several tracks are one undo step.
				std::map<uint64_t, std::vector<uint64_t>> byTrack;
				const std::vector<uint64_t> parts = selected("midiParts");
				if (parts.empty())
					return;
				for (const Json& part : m_eventDisplay->project().value("midiParts", Json::array()))
					if (const auto id = part.at("id").get<uint64_t>();
						std::find(parts.begin(), parts.end(), id) != parts.end())
						byTrack[part.at("track").get<uint64_t>()].push_back(id);
				Json commands = Json::array();
				for (const auto& [track, ids] : byTrack)
					commands.push_back({{"command", "midi.bounce"}, {"parameters", {{"parts", ids}}}});
				if (commands.size() == 1)
					m_binding.send("midi.bounce", commands[0].at("parameters"));
				else if (!commands.empty())
					m_binding.send("history.transaction",
						{{"description", m_strings.text("undo.bounceMidi")}, {"commands", std::move(commands)}});
			}});
		m_keys.enableWhen("midi.bounceMidi", hasParts);

		// Freeze MIDI Modifiers (p. 1103, #737) of the selected MIDI and instrument tracks.
		m_keys.add({"midi.freezeModifiersSelected",
			"Writes the MIDI modifiers, MIDI inserts, program, bank and delay of the selected MIDI and instrument "
			"tracks into their parts' events and sets them back.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/)
			{
				if (Json tracks = selectedNoteTracks(); !tracks.empty())
					m_binding.send("midi.freezeModifiers", {{"tracks", std::move(tracks)}},
						[this](const engine::Result& result)
						{
							if (!result.ok() && m_eventDisplay)
								m_eventDisplay->showRefusal(result.error);
						});
			}});
		m_keys.enableWhen("midi.freezeModifiersSelected",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/) { return !selectedNoteTracks().empty(); });

		// MIDI > Note Expression > Convert to Note Expression (p. 1316, #1515): the parts quantizing takes, an editor's
		// or the project window's selected ones, in one undo step.
		m_keys.add({"midi.convertToNoteExpression",
			"Turns the controller events of the edited or selected MIDI parts whose message their track's note "
			"expression setup assigns into the expression of the notes that sound at them.",
			[this, targetOf](ui::Window& window, Rml::Element* zone)
			{
				Json commands = Json::array();
				for (const auto& [part, notes] : targetOf(window, zone, false).first.parts)
					commands.push_back({{"command", "noteExpression.convert"}, {"parameters", {{"part", part}}}});
				if (commands.size() == 1)
					m_binding.send("noteExpression.convert", commands[0].at("parameters"));
				else if (!commands.empty())
					m_binding.send("history.transaction",
						{{"description", m_strings.text("undo.convertToNoteExpression")},
							{"commands", std::move(commands)}});
			}});
		m_keys.enableWhen("midi.convertToNoteExpression", hasTarget);
		// MIDI > Note Expression > Trim Note Expression to Note Length and Remove Note Expression (p. 1314).
		for (const auto& entry :
			{std::tuple{"midi.trimNoteExpression", "noteExpression.trim",
				 "Removes the selected notes' or parts' expression points that lie at or after their notes' ends, and "
				 "after a release phase ends, where they don't play."},
				std::tuple{"midi.removeNoteExpression", "noteExpression.remove",
					"Removes all note expression data from the selected notes or parts."}})
		{
			const char* id = std::get<0>(entry);
			const char* engine = std::get<1>(entry);
			const char* description = std::get<2>(entry);
			m_keys.add({id, description, [this, targetOf, engine](ui::Window& window, Rml::Element* zone)
				{
					const auto [target, parameters] = targetOf(window, zone, true);
					if (!target.parts.empty())
						m_binding.send(engine, parameters);
				}});
			m_keys.enableWhen(id, hasTarget);
		}

		// The key editor's keys for its selected notes (#679, reference manual p. 1214), key commands of its focus
		// zone that the Key Commands dialog binds to other keys: each acts on the editor whose zone the keys were
		// pressed in, the editor window's, the lower zone's or an in-place editor.
		struct NoteKeys
		{
			const char* id;
			const char* description;
			int semitones; // 0: delete
			const char* keys;
		};
		for (const NoteKeys& command : {NoteKeys{"keyEditor.transposeUp",
											"Transposes the key editor's selected notes up by a semitone, or with the "
											"Dynamics lane focused makes the "
											"selected dynamics a symbol louder.",
											1, "Up"},
				 NoteKeys{"keyEditor.transposeDown",
					 "Transposes the key editor's selected notes down by a semitone, or with the Dynamics lane focused "
					 "makes the selected dynamics a symbol softer.",
					 -1, "Down"},
				 NoteKeys{"keyEditor.transposeOctaveUp", "Transposes the key editor's selected notes up by an octave.",
					 12, "Shift+Up"},
				 NoteKeys{"keyEditor.transposeOctaveDown",
					 "Transposes the key editor's selected notes down by an octave.", -12, "Shift+Down"},
				 NoteKeys{"keyEditor.delete",
					 "Deletes the key editor's selected notes, or with a controller lane focused the selected "
					 "controller "
					 "events, or the Articulations lane's selected directions and attributes.",
					 0, "Delete"}})
		{
			ui::UiCommand added(command.id, command.description,
				[this, semitones = command.semitones](ui::Window& /*window*/, Rml::Element* zone)
				{
					ui::KeyEditor* keys = keyEditorOf(zone);
					if (keys == nullptr)
						return;
					if (semitones == 0)
						keys->removeSelected(zone);
					else if (std::abs(semitones) != 1 || !keys->stepDynamics(zone, semitones))
						keys->transpose(semitones);
				});
			added.repeats = command.semitones != 0; // holding Up or Down goes on transposing (#2109)
			m_keys.add(std::move(added));
			m_keys.bind({command.keys, command.id, Json::object(), "keyEditor"});
		}
		m_keys.bind({"Backspace", "keyEditor.delete", Json::object(), "keyEditor"});
		// In the controller lanes' zone too, so that it gets that zone and acts on the focused lane (#3004).
		m_keys.bind({"Delete", "keyEditor.delete", Json::object(), "controllerLanes"});
		m_keys.bind({"Up", "keyEditor.transposeUp", Json::object(), "controllerLanes"});
		m_keys.bind({"Down", "keyEditor.transposeDown", Json::object(), "controllerLanes"});
		m_keys.bind({"Backspace", "keyEditor.delete", Json::object(), "controllerLanes"});
		// Copy, Cut and Paste (Mod+C, Mod+X and Mod+V, reference manual pp. 1133, 1156, 1160, 1180, 1189): the selected
		// notes to the lane clipboard and back in at the project cursor, or in the zone of the controller lanes while a
		// controller lane has the keyboard focus its selected events, pasted on that lane (#2866).
		m_keys.add({"keyEditor.copy",
			"Copies the key editor's selected notes, or with a controller lane focused the selected controller events, "
			"to "
			"the lane clipboard. Notes paste on a controller lane as modulation.",
			[this](ui::Window& /*window*/, Rml::Element* zone)
			{
				if (ui::KeyEditor* keys = keyEditorOf(zone))
					keys->copySelected(zone);
			}});
		m_keys.enableWhen("keyEditor.copy", [this](ui::Window& /*window*/, Rml::Element* zone)
			{ return keyEditorOf(zone) != nullptr && keyEditorOf(zone)->canCopy(zone); });
		m_keys.add({"keyEditor.cut",
			"Cuts the key editor's selected notes, or with a controller lane focused the selected controller events, "
			"to "
			"the lane clipboard.",
			[this](ui::Window& /*window*/, Rml::Element* zone)
			{
				if (ui::KeyEditor* keys = keyEditorOf(zone))
					keys->cutSelected(zone);
			}});
		m_keys.enableWhen("keyEditor.cut", [this](ui::Window& /*window*/, Rml::Element* zone)
			{ return keyEditorOf(zone) != nullptr && keyEditorOf(zone)->canCopy(zone); });
		m_keys.add({"keyEditor.paste",
			"Pastes the notes on the lane clipboard at the project cursor into the key editor's editable part there, "
			"or "
			"with a controller lane focused the lane clipboard's controller events or notes on that lane.",
			[this](ui::Window& /*window*/, Rml::Element* zone)
			{
				if (ui::KeyEditor* keys = keyEditorOf(zone))
					keys->paste(zone);
			}});
		m_keys.enableWhen("keyEditor.paste", [this](ui::Window& /*window*/, Rml::Element* zone)
			{ return keyEditorOf(zone) != nullptr && keyEditorOf(zone)->canPaste(zone); });
		for (const char* zone : {"keyEditor", "controllerLanes"})
		{
			m_keys.bind({"Mod+X", "keyEditor.cut", Json::object(), zone});
			m_keys.bind({"Mod+C", "keyEditor.copy", Json::object(), zone});
			m_keys.bind({"Mod+V", "keyEditor.paste", Json::object(), zone});
		}
		// Right and Left Arrow in step input (p. 1220): the step input cursor, or the length of the chord whose keys
		// are held; with step input off they select the next or previous event, as elsewhere.
		for (const auto& [id, description, steps, keys] : {std::tuple{"keyEditor.stepRight",
															   "Moves the key editor's step input cursor a step right, "
															   "a rest, or makes the chord held a step longer. With "
															   "step input off it selects the next note.",
															   1, "Right"},
				 std::tuple{"keyEditor.stepLeft",
					 "Moves the key editor's step input cursor a step left, or makes the chord held a step shorter. "
					 "With step input off it selects the previous note.",
					 -1, "Left"}})
		{
			m_keys.add({id, description,
				[this, steps = steps](ui::Window& /*window*/, Rml::Element* zone)
				{
					if (ui::KeyEditor* editor = keyEditorOf(zone); editor != nullptr && !editor->step(steps))
						editor->selectNeighbour(steps > 0, false);
				},
				[this] { stopEditorSounds(); }});
			m_keys.bind({keys, id, Json::object(), "keyEditor"});
		}
		// With Shift they extend the selection (p. 1137).
		for (const bool next : {true, false})
		{
			const char* id = next ? "keyEditor.extendRight" : "keyEditor.extendLeft";
			m_keys.add({id,
				next ? "Adds the note or event after the last selected one to the selection of the key, drum or list "
					   "editor."
					 : "Adds the note or event before the first selected one to the selection of the key, drum or list "
					   "editor.",
				[this, next](ui::Window& /*window*/, Rml::Element* zone)
				{
					if (ui::KeyEditor* keys = keyEditorOf(zone))
						keys->selectNeighbour(next, true);
					else if (ui::ListEditor* list = listEditorOf(zone))
						list->selectNeighbour(next, true);
				},
				[this] { stopEditorSounds(); }});
			for (const char* zone : {"keyEditor", "listEditor"})
				m_keys.bind({next ? "Shift+Right" : "Shift+Left", id, Json::object(), zone});
		}
	}

	void AppUi::stopEditorSounds()
	{
		for (ui::MidiEditor* editor : {editorWindow(), lowerZoneEditor()})
		{
			if (editor != nullptr && editor->keyEditor() != nullptr)
				editor->keyEditor()->stopSound();
			if (editor != nullptr && editor->listEditor() != nullptr)
				editor->listEditor()->stopSound();
		}
		if (m_inPlace)
			for (const uint64_t track : m_inPlace->tracks())
				if (ui::KeyEditor* keys = m_inPlace->keyEditor(track))
					keys->stopSound();
	}

	ui::EventFilter AppUi::eventFilter(const std::string& id) const
	{
		if (id == "edit.selectAll")
			return [](int64_t, int64_t, bool) { return true; };
		if (id == "edit.selectNone")
			return [](int64_t, int64_t, bool) { return false; };
		if (id == "edit.invertSelection")
			return [](int64_t, int64_t, bool selected) { return !selected; };
		if (!m_eventDisplay || !m_transport.is_object())
			return {};
		// The project cursor, as it moves while playing, and the locators, in project ticks. An event without a length
		// counts as a tick long.
		const ui::TimeContext& time = m_eventDisplay->time();
		const auto ticks = [&time](double samples)
		{ return time.tempo.toTicks(std::llround(samples), time.sampleRate); };
		const int64_t cursor = ticks(m_eventDisplay->cursor() * time.sampleRate);
		if (id == "edit.selectInLoop")
			return [left = ticks(m_transport.value("left", 0.0)), right = ticks(m_transport.value("right", 0.0))](
					   int64_t start, int64_t end, bool) { return std::max(end, start + 1) > left && start < right; };
		if (id == "edit.selectFromStartToCursor")
			return [cursor](int64_t start, int64_t, bool) { return start < cursor; };
		if (id == "edit.selectFromCursorToEnd")
			return [cursor](int64_t start, int64_t end, bool) { return std::max(end, start + 1) > cursor; };
		if (id == "edit.selectUnderCursor")
			return [cursor](int64_t start, int64_t end, bool)
			{ return start <= cursor && std::max(end, start + 1) > cursor; };
		return {};
	}

	std::optional<AppUi::EditorCommand> AppUi::editorCommand(
		const std::string& id, ui::Window& window, Rml::Element* zone)
	{
		ui::KeyEditor* keys = keyEditorOf(zone);
		ui::ListEditor* list = keys == nullptr ? listEditorOf(zone) : nullptr;
		if (ui::AudioPartEditor* audio = audioPartEditorOf(zone))
		{
			if (id == "tool.combineSelectionTools")
				return EditorCommand{true, [audio] { audio->toggleCombineSelection(); }};
			if (id.rfind("tool.", 0) == 0)
			{
				const std::string name = id.substr(5);
				if (name != "next" && name != "previous" && !ui::audioPartToolFromName(name))
					return EditorCommand{false, {}};
				return EditorCommand{true, [audio, name] { audio->chooseTool(name); }};
			}
		}
		if (keys == nullptr && list == nullptr)
			return std::nullopt;
		const bool selection = keys != nullptr ? keys->hasSelection() : list->hasSelection();
		if (const ui::EventFilter filter = eventFilter(id))
			return EditorCommand{
				true, [=] { keys != nullptr ? keys->selectWhere(filter) : list->selectWhere(filter); }};
		if (id == "edit.selectPrevious" || id == "edit.selectNext")
			return EditorCommand{true, [=, next = id == "edit.selectNext"]
				{ keys != nullptr ? keys->selectNeighbour(next, false) : list->selectNeighbour(next, false); }};
		if (id == "edit.duplicate")
			return EditorCommand{
				selection, [=] { keys != nullptr ? keys->repeatSelected(1) : list->repeatSelected(1); }};
		if (id == "edit.repeat")
			return EditorCommand{selection, [this, &window, zone] { openRepeatEvents(window, *zone); }};
		if (const std::optional<std::string> action = ui::AudioPartEditor::nudgeAction(id))
		{
			if (list != nullptr)
				return EditorCommand{selection, [=] { list->nudge(*action); }};
			// The key editor has no nudges of the notes' ends yet: their keys do nothing there, not to the project
			// window's events either.
			const bool moves = *action == "left" || *action == "right";
			return EditorCommand{selection && moves, [=] { keys->nudge(*action == "left"); }};
		}
		if (keys == nullptr)
			return std::nullopt;
		// The key and drum editor's own Snap; an in-place editor has none in its toolbar, so J there is the project
		// window's.
		if (id == "edit.snap" && keys->zoomsTime())
			return EditorCommand{true, [=] { keys->toggleSnap(); }};
		if (id.rfind("tool.", 0) == 0 && id != "tool.combineSelectionTools")
			return EditorCommand{true, [=] { keys->chooseTool(id.substr(5)); }};
		// An in-place editor's time axis is the project window's.
		if (const std::optional<std::string> action = ui::AudioPartEditor::zoomAction(id); action && keys->zoomsTime())
			return EditorCommand{keys->canZoom(*action), [=] { keys->zoom(*action); }};
		return std::nullopt;
	}

	ui::ListEditor* AppUi::listEditorOf(const Rml::Element* zone)
	{
		for (ui::MidiEditor* editor : {editorWindow(), lowerZoneEditor()})
			if (ui::ListEditor* list = editor != nullptr ? editor->listEditor() : nullptr;
				list != nullptr && zone != nullptr && list->zone() == zone)
				return list;
		return nullptr;
	}

	// The key editor whose focus zone is this element: the editor window's or the lower zone's key editor, or an
	// in-place editor's, null when no editor's zone is it. The key commands keyEditor.* and edit.mute/edit.unmute act
	// on the editor the keys were pressed in (#679, #2342).
	ui::KeyEditor* AppUi::keyEditorOf(Rml::Element* zone)
	{
		for (ui::MidiEditor* editor : {editorWindow(), lowerZoneEditor()})
			if (ui::KeyEditor* keys = editor != nullptr ? editor->keyEditor() : nullptr;
				keys != nullptr && keys->hasZone(zone))
				return keys;
		if (m_inPlace)
			for (const uint64_t track : m_inPlace->tracks())
				if (ui::KeyEditor* keys = m_inPlace->keyEditor(track); keys != nullptr && keys->hasZone(zone))
					return keys;
		return nullptr;
	}

	// The audio part editor whose focus zone is this element, null when no editor's zone is it (the nudge key
	// commands, p. 1567).
	ui::AudioPartEditor* AppUi::audioPartEditorOf(Rml::Element* zone)
	{
		for (ui::MidiEditor* editor : {editorWindow(), lowerZoneEditor()})
			if (ui::AudioPartEditor* audio = editor != nullptr ? editor->audioPartEditor() : nullptr;
				audio != nullptr && zone != nullptr && audio->zone() == zone)
				return audio;
		return nullptr;
	}

	void AppUi::openDevicePanel(const std::string& device, const std::string& panel)
	{
		auto* document = dynamic_cast<Rml::ElementDocument*>(m_devicePanel.get());
		if (m_shell.find(m_devicePanelWindow) != nullptr && document != nullptr)
		{
			document->SetAttribute("device", device);
			document->SetAttribute("panel", panel);
			document->Show(); // its show event loads the device
			m_shell.raise(m_devicePanelWindow);
			return;
		}
		// Large enough for the Edit Panel and Device Structure windows, which open in it.
		document = &openWindow(m_devicePanelWindow, "devicePanel", m_strings.text("devicePanel.title"), {640, 440},
			"midi-device-panel.rml");
		m_devicePanel = document->GetObserverPtr();
		document->SetAttribute("device", device);
		document->SetAttribute("panel", panel);
		document->Show();
		m_docking.saveWindows();
	}
}
