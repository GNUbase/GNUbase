// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/appui.h"

#include "app/uitools.h"
#include "platform/files.h"
#include "platform/log.h"
#include "platform/text.h"
#include "ui/automationpanel.h"
#include "ui/chordpads.h"
#include "ui/controlroompanel.h"
#include "ui/displays.h"
#include "ui/fonts.h"
#include "ui/historypanel.h"
#include "ui/inspector.h"
#include "ui/instrumentrack.h"
#include "ui/keyeditor.h"
#include "ui/listeditor.h"
#include "ui/localization.h"
#include "ui/meterpanel.h"
#include "ui/pannerview.h"
#include "ui/performancemonitor.h"
#include "ui/poolpanel.h"
#include "ui/stringtable.h"
#include "ui/timeformat.h"
#include "ui/videoplayer.h"
#include "ui/widgets.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/StringUtilities.h>
#include <RmlUi/Lua.h>
#include <SDL3/SDL_mouse.h>
#include <lauxlib.h>
#include <lua.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::app
{
	namespace
	{
		// A click on an entry of a plugin host menu: reports the entry's action and whether it is the plugin's own.
		class HostMenuListener final : public Rml::EventListener
		{
		public:
			explicit HostMenuListener(std::function<void(bool, uint32_t)> chosen) : m_chosen(std::move(chosen)) {}
			HostMenuListener(const HostMenuListener&) = delete;
			HostMenuListener& operator=(const HostMenuListener&) = delete;
			HostMenuListener(HostMenuListener&&) = delete;
			HostMenuListener& operator=(HostMenuListener&&) = delete;
			~HostMenuListener() override = default;

			void ProcessEvent(Rml::Event& event) override
			{
				if (event.GetId() != Rml::EventId::Click)
					return;
				const Rml::Element* target = event.GetTargetElement();
				const Rml::Element* item = nullptr;
				if (target != nullptr)
					item = target->GetTagName() == "menuitem" ? target : target->Closest("menuitem");
				if (item == nullptr || item->HasAttribute("disabled") || !item->HasAttribute("host-menu-action"))
					return;
				m_chosen(item->HasAttribute("host-menu-plugin"),
					static_cast<uint32_t>(item->GetAttribute<int>("host-menu-action", 0)));
			}

		private:
			std::function<void(bool, uint32_t)> m_chosen;
		};

		std::string hostMenuLabelRml(const ui::StringTable& strings, const engine::Json& item)
		{
			if (const auto id = item.find("string"); id != item.end() && id->is_string())
			{
				ui::StringTable::Arguments arguments;
				if (const auto found = item.find("arguments"); found != item.end() && found->is_object())
					for (const auto& [name, value] : found->items())
						if (value.is_string())
							arguments[name] = value.get<std::string>();
				return ui::localizedRml(strings, id->get<std::string>(), arguments);
			}
			return R"(<span data-i18n-user="">)" + Rml::StringUtilities::EncodeRml(item.value("label", std::string())) +
				"</span>";
		}

		std::string hostMenuItemsRml(const ui::StringTable& strings, const engine::Json& items, size_t& index)
		{
			std::string rml;
			while (index < items.size())
			{
				const engine::Json& item = items.at(index++);
				const std::string kind = item.value("kind", std::string("entry"));
				if (kind == "endSubmenu")
					break;
				if (kind == "separator")
				{
					rml += "<menuseparator/>";
					continue;
				}
				const bool enabled = item.value("enabled", true);
				if (kind == "beginSubmenu")
				{
					rml += R"(<menuitem class="plugin-host-submenu")" + std::string(enabled ? "" : R"( disabled="")") +
						">" + hostMenuLabelRml(strings, item) + "<menu>";
					rml += hostMenuItemsRml(strings, items, index);
					rml += "</menu></menuitem>";
					continue;
				}
				if (kind != "entry")
					continue;
				rml += "<menuitem";
				if (item.value("checked", false))
					rml += R"( class="checked")";
				rml += R"( host-menu-action=")" + std::to_string(item.value("action", uint32_t{0})) + "\"";
				if (item.value("plugin", false))
					rml += R"( host-menu-plugin="")";
				if (!enabled)
					rml += R"( disabled="")";
				rml += ">" + hostMenuLabelRml(strings, item) + "</menuitem>";
			}
			return rml;
		}

		// Listens to a dialog's end: the button with the result runs run, Cancel and Escape nothing.
		class DialogAnswer final : public Rml::EventListener
		{
		public:
			DialogAnswer(Rml::ElementDocument& dialog, std::string result, std::function<void()> run)
				: m_dialog(dialog.GetObserverPtr()), m_result(std::move(result)), m_run(std::move(run))
			{
				dialog.AddEventListener(ui::g_dialogCloseEvent, this);
			}
			~DialogAnswer() override
			{
				if (Rml::Element* dialog = m_dialog.get())
					dialog->RemoveEventListener(ui::g_dialogCloseEvent, this);
			}
			DialogAnswer(const DialogAnswer&) = delete;
			DialogAnswer& operator=(const DialogAnswer&) = delete;
			DialogAnswer(DialogAnswer&&) = delete;
			DialogAnswer& operator=(DialogAnswer&&) = delete;

			void ProcessEvent(Rml::Event& event) override
			{
				if (event.GetType() == ui::g_dialogCloseEvent &&
					event.GetParameter<Rml::String>("result", "") == m_result)
					m_run();
			}

		private:
			Rml::ObserverPtr<Rml::Element> m_dialog;
			std::string m_result;
			std::function<void()> m_run;
		};

		// Listens to the failed plugins' notice (resources/ui/plugin-failed.rml, #65): Reload reloads every plugin the
		// notice offers, and Close and Escape close it. Reload has no result attribute, so the notice stays open while
		// the reloads run and one that fails shows its error in it.
		class PluginFailedNotice final : public Rml::EventListener
		{
		public:
			PluginFailedNotice(Rml::ElementDocument& dialog, std::function<void()> reload) : m_reload(std::move(reload))
			{
				if (Rml::Element* button = dialog.GetElementById("plugin-failed-reload"))
				{
					m_button = button->GetObserverPtr();
					button->AddEventListener(Rml::EventId::Click, this);
				}
			}
			~PluginFailedNotice() override
			{
				if (Rml::Element* button = m_button.get())
					button->RemoveEventListener(Rml::EventId::Click, this);
			}
			PluginFailedNotice(const PluginFailedNotice&) = delete;
			PluginFailedNotice& operator=(const PluginFailedNotice&) = delete;
			PluginFailedNotice(PluginFailedNotice&&) = delete;
			PluginFailedNotice& operator=(PluginFailedNotice&&) = delete;

			void ProcessEvent(Rml::Event& event) override
			{
				const Rml::Element* button = m_button.get();
				if (event.GetId() == Rml::EventId::Click && button != nullptr && !button->HasAttribute("disabled") &&
					m_reload)
					m_reload();
			}

		private:
			Rml::ObserverPtr<Rml::Element> m_button;
			std::function<void()> m_reload;
		};

		// Listens to the menus a plugin editor's header opens (g_menuOpenEvent, #69): the header's window grows for the
		// room a menu needs, as a floating strip's window does (#2443).
		class HeaderMenu final : public Rml::EventListener
		{
		public:
			explicit HeaderMenu(std::function<void(Rml::ElementDocument&, float)> opened) : m_opened(std::move(opened))
			{
			}
			HeaderMenu(const HeaderMenu&) = delete;
			HeaderMenu& operator=(const HeaderMenu&) = delete;
			HeaderMenu(HeaderMenu&&) = delete;
			HeaderMenu& operator=(HeaderMenu&&) = delete;
			~HeaderMenu() override = default;

			void ProcessEvent(Rml::Event& event) override
			{
				const Rml::Element* target = event.GetTargetElement();
				Rml::ElementDocument* document = target != nullptr ? target->GetOwnerDocument() : nullptr;
				if (document != nullptr && event.GetType() == ui::g_menuOpenEvent)
					m_opened(*document, event.GetParameter("bottom", 0.0F));
			}

		private:
			std::function<void(Rml::ElementDocument&, float)> m_opened;
		};

		// The frame window's outer rectangle of an editor event (plugin.editorOpened or plugin.editorFrame), if it has
		// one.
		std::optional<ui::Rect> editorFrameOf(const engine::Json& data)
		{
			const engine::Json frame = data.value("frame", engine::Json());
			if (frame.is_object())
				return ui::Rect{
					frame.value("x", 0), frame.value("y", 0), frame.value("width", 0), frame.value("height", 0)};
			if (data.contains("x") && data.contains("y") && data.contains("width") && data.contains("height"))
				return ui::Rect{
					data.value("x", 0), data.value("y", 0), data.value("width", 0), data.value("height", 0)};
			return std::nullopt;
		}

		// GNUbase's fonts, which documents need, then the themes.
		ui::Themes fontsAndThemes(const std::filesystem::path& resources)
		{
			ui::Fonts(resources / "fonts").load();
			return ui::Themes(resources);
		}

		// The windows with the program's icon, before the first one opens. On Windows they have the executable's.
		ui::SdlWindowSystem& withIcon(
			ui::SdlWindowSystem& windows, [[maybe_unused]] const std::filesystem::path& resources)
		{
#ifndef _WIN32
			windows.loadIcon(resources / "icon" / "gnubase.png");
#endif
			return windows;
		}

		// The Lua state the documents run in: GNUbase's print, instead of the plugin's, which writes into RmlUi's
		// log (kept in the registry: the plugin changes the stack), then the UI's functions.
		void initLua(scripting::Runtime& lua, ui::Shell& shell)
		{
			lua_State* state = lua.state();
			lua_getglobal(state, "print");
			const int print = luaL_ref(state, LUA_REGISTRYINDEX);
			Rml::Lua::Initialise(state); // until Rml::Shutdown
			lua_rawgeti(state, LUA_REGISTRYINDEX, print);
			luaL_unref(state, LUA_REGISTRYINDEX, print);
			lua_setglobal(state, "print");
			addUiFunctions(lua, shell);
		}

		// The tracks that track.import or track.export left out (skipped) as the notice says them: the table's
		// notices.exportTracksLeftOut, one form for a single track and another for several, with their names as user
		// data in a span of their own. Empty if none stayed behind.
		std::string leftOut(const ui::StringTable& strings, const engine::Json& result)
		{
			const engine::Json& skipped = result.at("skipped");
			if (skipped.empty())
				return {};
			std::string names;
			for (const engine::Json& track : skipped)
				names += (names.empty() ? "" : ", ") + track.at("name").get<std::string>();
			return ui::localizedRml(strings, "notices.exportTracksLeftOut", skipped.size(), {{"tracks", names}});
		}

		// The key command assignments as an HTML table (reference manual p. 1560): every command with the keys that run
		// it, by category. File > Export > Key Command Assignments writes it, in the language the UI speaks: its title,
		// heading and column heads are the table's, while command names and keys are the engine's and the platform's.
		std::string keyAssignmentsHtml(const ui::StringTable& strings, const engine::Json& assignments)
		{
			const auto escape = [](const std::string& text)
			{
				std::string escaped;
				for (const char character : text)
				{
					if (character == '&')
						escaped += "&amp;";
					else if (character == '<')
						escaped += "&lt;";
					else if (character == '>')
						escaped += "&gt;";
					else if (character == '"')
						escaped += "&quot;";
					else
						escaped += character;
				}
				return escaped;
			};
			const auto parameters = [](const engine::Json& values)
			{
				if (!values.is_object() || values.empty())
					return std::string();
				std::vector<std::string> names;
				for (const auto& item : values.items())
					names.push_back(item.key());
				std::sort(names.begin(), names.end());
				std::string text = " (";
				bool first = true;
				for (const std::string& name : names)
				{
					if (!first)
						text += ", ";
					first = false;
					const engine::Json& value = values.at(name);
					text += name + ": " + (value.is_string() ? value.get<std::string>() : value.dump());
				}
				return text + ")";
			};
			const std::string title = escape(strings.text("keyCommands.assignmentsTitle"));
			std::ostringstream html;
			html << "<!DOCTYPE html>\n<html lang=\"en\">\n<head>\n<meta charset=\"utf-8\">\n"
					"<title>"
				 << title
				 << "</title>\n<style>\n"
					"body { font-family: sans-serif; margin: 2em; }\n"
					"table { border-collapse: collapse; }\n"
					"th, td { border: 1px solid #808080; padding: 0.3em 0.8em; text-align: left; vertical-align: top; "
					"}\n"
					"th { background: #eeeeee; }\n</style>\n</head>\n<body>\n<h1>"
				 << title
				 << "</h1>\n"
					"<table>\n<thead><tr><th>"
				 << escape(strings.text("keyCommands.assignmentsCategory")) << "</th><th>"
				 << escape(strings.text("keyCommands.assignmentsCommand")) << "</th><th>"
				 << escape(strings.text("keyCommands.assignmentsKey")) << "</th></tr></thead>\n<tbody>\n";
			for (const engine::Json& entry : assignments)
			{
				const std::string command = entry.at("command").get<std::string>();
				std::string keys;
				for (const engine::Json& key : entry.at("keys"))
					keys += (keys.empty() ? "" : ", ") + escape(key.get<std::string>());
				html << "<tr><td>" << escape(command.substr(0, command.find('.'))) << "</td><td>"
					 << escape(command + parameters(entry.at("parameters"))) << "</td><td>" << keys << "</td></tr>\n";
			}
			html << "</tbody>\n</table>\n</body>\n</html>\n";
			return html.str();
		}

		// Whether an editor view can link its cursors and zoom with the project window (reference manual p. 89): the
		// lower zone's key, drum or audio part editor, not the list editor or the sample editor.
		bool linksCursors(const engine::Json& view)
		{
			const std::string content = view.value("content", std::string("key"));
			return view.value("open", false) && !view.value("trackLoop", false) &&
				(content == "key" || content == "drum" || content == "audioPart");
		}

		struct ProjectPanel
		{
			const char* id;
			const char* title;
			const char* zone;
		};

		constexpr std::array<ProjectPanel, 8> g_projectPanels{{
			{"channel", "panel.channel", "channel"},
			{"inspector", "panel.inspector", "left"},
			{"visibility", "panel.visibility", "left"},
			{"lowerEditorInspector", "panel.editor", "left"},
			{"editor", "panel.editor", "lower"},
			{"meter", "panel.meter", "right"},
			{"automation", "panel.automation", "right"},
			{"controlRoomPanel", "panel.controlRoom", "right"},
		}};

		// The event display's commands (ui::EventDisplay::actions) and the reference's keys for them in the project
		// window (manual p. 1573), if it has any.
		struct ProjectCommand
		{
			const char* id;
			const char* description;
			const char* keys;
		};

		constexpr std::array<ProjectCommand, 124> g_projectCommands{{
			{"zoom.in", "Zooms the project window, or the focused key, drum, audio part or sample editor, in.", "H"},
			{"zoom.out", "Zooms the project window, or the focused key, drum, audio part or sample editor, out.", "G"},
			{"zoom.inVertically", "Makes the project window's tracks or the focused audio part editor's lanes taller.",
				"Shift+H"},
			{"zoom.outVertically", "Makes the project window's tracks or the focused audio part editor's lanes lower.",
				"Shift+G"},
			{"zoom.full",
				"Shows the whole project in the project window, or the whole range of the focused key, drum, audio "
				"part or sample editor.",
				"Shift+F"},
			{"zoom.toSelection", "Zooms the project window so that the selection fills it, across and down.", "Alt+S"},
			{"zoom.toSelectionHorizontally", "Zooms the project window so that the selection fills it across.",
				nullptr},
			{"zoom.undo",
				"Undoes the last zoom of the project window or the focused key, drum, audio part or sample editor.",
				nullptr},
			{"zoom.redo",
				"Redoes the last undone zoom of the project window or the focused key, drum, audio part or sample "
				"editor.",
				nullptr},
			{"view.autoScroll",
				"Switches the auto-scroll of the project window, or of the focused key, drum or audio part editor, on "
				"or off.",
				"F"},
			{"edit.linkProjectCursors",
				"Links the timelines and zoom of the project window and the lower zone's key, drum or audio part "
				"editor.",
				nullptr},
			// Nudge Cursor Left and Right (reference manual p. 300), bound everywhere with the transport's keys.
			{"locate.nudgeCursorLeft", "Moves the project cursor left by a grid step.", nullptr},
			{"locate.nudgeCursorRight", "Moves the project cursor right by a grid step.", nullptr},
			// Editing parts and events (docs/features/parts-and-events.md); Backspace deletes too.
			{"edit.delete",
				"Deletes the selection range, or without one the selected events; in the pool, its selected clips and "
				"folders; in an editor with the keyboard focus, what is selected there.",
				"Delete"},
			{"edit.mute", "Mutes the selected events.", "Shift+M"},
			{"edit.unmute", "Unmutes the selected events.", "Shift+U"},
			{"edit.lock", "Locks the selected events.", "Mod+Shift+L"},
			{"edit.unlock", "Unlocks the selected events.", "Mod+Shift+U"},
			{"edit.group", "Groups the selected events, so that they are edited together.", "Mod+G"},
			{"edit.ungroup", "Dissolves the groups of the selected events.", "Mod+U"},
			{"edit.splitAtCursor", "Splits the selected events, or all there, at the project cursor.", "Alt+X"},
			{"edit.splitLoop", "Splits the selected events, or all there, at the locators.", nullptr},
			{"edit.glue", "Glues the selected events together.", nullptr},
			{"edit.duplicate", "Duplicates the selected events, or copies the selection range's contents to its end.",
				"Mod+D"},
			{"edit.repeat", "Opens the Repeat Events dialog for the selected events.", "Mod+K"},
			{"edit.fillLoop", "Fills the locator range with copies of the selected events.", nullptr},
			{"edit.toRealCopy", "Converts the selected shared copies to real copies.", nullptr},
			// Tempo detection and tempo from MIDI (docs/features/tempo-detection.md).
			{"tempo.detection", "Opens the Tempo Detection dialog for the selected audio event or MIDI part.", nullptr},
			{"midi.calculateTempo",
				"Opens the Calculate Tempo from MIDI Events dialog for the edited or selected MIDI parts.", nullptr},
			// Process Tempo, Process Bars and warp markers (docs/features/time-warp.md).
			{"tempo.openProcessTempo", "Opens the Process Tempo dialog for the locator range.", nullptr},
			{"tempo.openProcessBars", "Opens the Process Bars dialog.", nullptr},
			{"audio.setDefinitionFromTempo",
				"Opens the Set Definition from Tempo dialog for the selected audio events.", nullptr},
			{"audio.copyWarpMarkers", "Copies the warp markers of the first selected audio event.", nullptr},
			{"audio.pasteWarpMarkers", "Pastes the copied warp markers into the selected audio events.", nullptr},
			// Fades and crossfades (docs/features/fades.md), with the reference's key for Crossfade (manual p. 388).
			{"audio.fadeInToRange", "Fades the audio events in the selection range in up to the range's start.",
				nullptr},
			{"audio.fadeOutFromRange", "Fades the audio events in the selection range out from the range's end.",
				nullptr},
			{"audio.adjustFadesToRange", "Adjusts the fades of the audio events in the selection range to it.",
				nullptr},
			{"audio.crossfade",
				"Crossfades the selected audio events, or opens the crossfade editor for their crossfade.", "X"},
			{"audio.crossfadeEditor", "Opens the crossfade editor for the crossfade of the selected audio events.",
				nullptr},
			{"audio.removeFadeIn", "Removes the fade in of the selected audio events.", nullptr},
			{"audio.removeFadeOut", "Removes the fade out of the selected audio events.", nullptr},
			{"audio.removeFades", "Removes the fades and crossfades of the selected audio events.", nullptr},
			{"audio.fadeEditor", "Opens the fade dialog for the selected audio events.", nullptr},
			{"audio.applyStandardFadeIn", "Gives the selected audio events the default fade in.", nullptr},
			{"audio.applyStandardFadeOut", "Gives the selected audio events the default fade out.", nullptr},
			// The audio functions (docs/features/audio-functions.md).
			{"audio.closeGapsCrossfade", "Closes gaps between selected audio events with crossfades.", nullptr},
			{"audio.closeGapsTimeStretch", "Closes gaps between selected audio events with time stretch.", nullptr},
			{"audio.deleteOverlaps", "Deletes overlaps between selected audio events.", nullptr},
			{"audio.detectSilence", "Opens the Detect Silence dialog for the selected audio events or pool clips.",
				nullptr},
			{"audio.spectrumAnalyzer", "Opens the Spectrum Analyzer for selected audio events or pool clips.", nullptr},
			{"audio.statistics", "Opens Statistics for selected audio events or pool clips.", nullptr},
			// Sampler tracks (docs/features/sampler-track.md).
			{"audio.createSamplerTrack", "Creates a sampler track that plays the first selected audio event.", nullptr},
			// Warping (docs/features/warp.md).
			{"audio.flatten",
				"Renders the real-time warping and pitch edits of the selected audio events into new files.", nullptr},
			{"audio.unstretch", "Removes the real-time stretching from the selected audio events' clips.", nullptr},
			// Volume curves (docs/features/volume-curves.md).
			{"audio.removeVolumeCurve",
				"Resets the volume curves of the audio events in the selection range, or of the selected ones.",
				nullptr},
			// Invert Phase On/Off (reference manual pp. 276-277, #2178).
			{"audio.invertPhase",
				"Toggles the phase of the selected audio events, or of the audio events in the selection range.",
				nullptr},
			// Audio parts (docs/features/audio-parts.md).
			{"audio.eventsToPart", "Puts the selected audio events into an audio part.", nullptr},
			{"audio.dissolvePart", "Makes the events of the selected audio parts events of their own.", nullptr},
			// Bounce Selection (docs/features/bounce-selection.md).
			{"audio.bounceSelection",
				"Asks whether to replace the selected audio events and parts, and renders them into new files.",
				nullptr},
			{"edit.slipContentLeft",
				"Moves the content of the selected events left under their borders by a grid step.", nullptr},
			{"edit.slipContentRight",
				"Moves the content of the selected events right under their borders by a grid step.", nullptr},
			{"edit.nudgeLeft", "Moves the selected events, or the selection range without its contents, left.",
				"Mod+Left"},
			{"edit.nudgeRight", "Moves the selected events, or the selection range without its contents, right.",
				"Mod+Right"},
			{"edit.nudgeStartLeft", "Moves the start of the selected events or the selection range left.", "Alt+Left"},
			{"edit.nudgeStartRight", "Moves the start of the selected events or the selection range right.",
				"Alt+Shift+Right"},
			{"edit.nudgeEndLeft", "Moves the end of the selected events or the selection range left.",
				"Alt+Shift+Left"},
			{"edit.nudgeEndRight", "Moves the end of the selected events or the selection range right.", "Alt+Right"},
			// The selection range's top and bottom, with the reference's keys (manual p. 289).
			{"edit.nudgeTopUp", "Moves the top of the selection range up a track.", "Alt+Up"},
			{"edit.nudgeTopDown", "Moves the top of the selection range down a track.", "Alt+Shift+Down"},
			{"edit.nudgeBottomUp", "Moves the bottom of the selection range up a track.", "Alt+Shift+Up"},
			{"edit.nudgeBottomDown", "Moves the bottom of the selection range down a track.", "Alt+Down"},
			{"edit.moveStartToCursor", "Moves the selected events so that they start at the project cursor.", "Mod+L"},
			{"edit.moveEndToCursor", "Moves the selected events so that they end at the project cursor.", nullptr},
			{"edit.toSelectedTrack",
				"Moves the selected events, or what lies in the selection range, onto the selected track and the "
				"tracks after it.",
				nullptr},
			{"edit.toFront", "Brings the selected events in front of those they overlap.", "U"},
			{"edit.toBack", "Sends the selected events behind those they overlap.", nullptr},
			{"edit.nudgeContentsLeft", "Moves what lies in the selection range, or else the selected events, left.",
				nullptr},
			{"edit.nudgeContentsRight", "Moves what lies in the selection range, or else the selected events, right.",
				nullptr},
			{"edit.selectAll", "Selects every event in the project window or the focused MIDI editor.", "Mod+A"},
			{"edit.selectNone", "Selects no events.", "Mod+Shift+A"},
			{"edit.invertSelection", "Selects the events that aren't selected, and no others.", "Mod+Alt+I"},
			{"edit.selectInLoop", "Selects the events between the locators.", nullptr},
			{"edit.selectFromStartToCursor", "Selects the events that end before the project cursor.", nullptr},
			{"edit.selectFromCursorToEnd", "Selects the events that start after the project cursor.", nullptr},
			{"edit.selectUnderCursor", "Selects the events at the project cursor on the selected tracks.", nullptr},
			{"edit.selectOnSelectedTracks", "Selects every event on the selected tracks.", nullptr},
			{"edit.leftSelectionSideToCursor", "Moves the start of the selection range to the project cursor.",
				nullptr},
			{"edit.rightSelectionSideToCursor", "Moves the end of the selection range to the project cursor.", nullptr},
			// Left and Right (reference manual p. 253); Up and Down are the track list's track.selectPrevious and
			// track.selectNext (p. 218).
			{"edit.selectPrevious", "Selects the event before the selected one on its track.", "Left"},
			{"edit.selectNext", "Selects the event after the selected one on its track.", "Right"},
			{"edit.locatorsToSelection", "Sets the locators around the selection range or the selected events.", "P"},
			// Range editing (docs/features/range-editing.md), with the reference's keys (manual pp. 1562-1563).
			{"edit.cut", "Cuts the selected automation points, or else the selection range or the selected events.",
				"Mod+X"},
			{"edit.copy", "Copies the selected automation points, or else the selection range or the selected events.",
				"Mod+C"},
			{"edit.paste",
				"Pastes what was copied last: automation points at the project cursor, or else the clipboard at the "
				"selection range's start or the project cursor.",
				"Mod+V"},
			{"edit.cutTime", "Cuts the selection range and closes the gap.", "Mod+Shift+X"},
			{"edit.deleteTime", "Deletes the selection range and closes the gap.", "Shift+Backspace"},
			{"edit.pasteTime", "Pastes the clipboard and moves what comes after it to make room.", "Mod+Shift+V"},
			{"edit.pasteAtOrigin", "Pastes the clipboard where it was copied from.", "Alt+V"},
			{"edit.pasteRelative", "Pastes the clipboard as far from the project cursor as it was when copied.",
				"Shift+V"},
			{"edit.insertSilence", "Inserts silence as long as the selection range at its start.", "Mod+Shift+E"},
			{"edit.splitRange", "Splits the events at the selection range's edges.", "Shift+X"},
			{"edit.cropRange", "Crops the events that cross the selection range's edges to it.", nullptr},
			{"edit.globalCopy", "Copies everything between the locators to the clipboard.", nullptr},
			{"edit.fillRange", "Fills the selection range with copies of the clipboard.", nullptr},
			{"edit.cutHead",
				"Deletes everything before the selection range on its tracks, or before the project cursor.", nullptr},
			{"edit.cutTail", "Deletes everything after the selection range on its tracks, or after the project cursor.",
				nullptr},
			// Snap and grid (docs/features/snap.md).
			{"edit.snap", "Switches the project's snap, or the focused key or drum editor's own, on or off.", "J"},
			{"edit.snapPointToCursor", "Sets the snap point of the selected audio events at the project cursor.",
				nullptr},
			// The tools (docs/features/tools.md), with the reference's keys (manual p. 1569).
			{"tool.objectSelection",
				"Chooses the object selection tool in the project window or the focused key, drum or audio part "
				"editor.",
				"1"},
			{"tool.rangeSelection",
				"Chooses the range selection tool in the project window or the focused key, drum or audio part editor.",
				"2"},
			{"tool.split",
				"Chooses the split tool in the project window or the focused key, drum or audio part editor.", "3"},
			{"tool.glue", "Chooses the glue tool in the project window or the focused key, drum or audio part editor.",
				"4"},
			{"tool.erase",
				"Chooses the erase tool in the project window or the focused key, drum or audio part editor.", "5"},
			{"tool.zoom", "Chooses the zoom tool in the project window or the focused key, drum or audio part editor.",
				"6"},
			{"tool.mute", "Chooses the mute tool in the project window or the focused key, drum or audio part editor.",
				"7"},
			{"tool.draw", "Chooses the draw tool in the project window or the focused key, drum or audio part editor.",
				"8"},
			{"tool.play", "Chooses the play tool in the project window or the audio part editor.", "9"},
			{"tool.line", "Chooses the line tool in the project window or the focused key or drum editor.", nullptr},
			{"tool.comp", "Chooses the comp tool in the project window or the focused audio part editor.", nullptr},
			{"tool.timeWarp",
				"Chooses the time warp tool in the project window or the focused key, drum or audio part editor.",
				nullptr},
			{"tool.color", "Chooses the color tool in the project window.", nullptr},
			{"tool.previous", "Chooses the previous tool of the project window or the focused key or drum editor.",
				"F9"},
			{"tool.next", "Chooses the next tool of the project window or the focused key or drum editor.", "F10"},
			{"tool.combineSelectionTools", "Switches combining the selection tools on or off.", "Alt+Shift+1"},
		}};

		// Whether a project command's keys work in the zone of a key editor (also drum and in-place) or of a list
		// editor too, where the command acts on the editor (AppUi::editorCommand, #2896, #2897, #2898): Left and Right
		// in a key editor are the step input's, and the list editor has its zoom and tools in its toolbar only.
		bool bindInEditor(const std::string& id, bool list)
		{
			if (id == "edit.selectAll" || id == "edit.selectNone" || id == "edit.invertSelection" ||
				id == "edit.duplicate" || id == "edit.repeat" || id == "edit.snap" ||
				ui::AudioPartEditor::nudgeAction(id))
				return true;
			if (list)
				return id == "edit.selectPrevious" || id == "edit.selectNext";
			return id == "edit.mute" || id == "edit.unmute" || ui::AudioPartEditor::zoomAction(id) ||
				(id.rfind("tool.", 0) == 0 && id != "tool.combineSelectionTools");
		}

		// The transport controls' displays that the enter.* commands edit, with the reference's keys (manual
		// pp. 311-312, 1570).
		struct EnterCommand
		{
			const char* field;
			const char* id;
			const char* description;
			const char* keys;
		};

		constexpr std::array<EnterCommand, 6> g_enterCommands{{
			{"left", "enter.leftLocator", "Edits the left locator in the transport bar.", "Shift+L"},
			{"right", "enter.rightLocator", "Edits the right locator in the transport bar.", "Shift+R"},
			{"position", "enter.position", "Edits the project cursor position in the transport bar.", "Shift+P"},
			{"length", "enter.length", "Edits the locator range duration in the transport bar.", "Shift+D"},
			{"tempo", "enter.tempo", "Edits the tempo in the transport bar.", "Shift+T"},
			{"signature", "enter.signature", "Edits the time signature in the transport bar.", "Shift+C"},
		}};

		// A new transport panel's size in dp until it takes the width of its shown sections (ui::TransportPanelFit),
		// and the one it keeps without a display or without a shown section.
		constexpr ui::Size g_transportPanelSize{1100, 48};
		// The time display window at each of its sizes (ui.timeDisplay), in dp: a line twice the height of the font
		// size of the theme's timeDisplaySizes for the digits, with room around it (#566).
		constexpr std::array<ui::Size, 5> g_timeDisplaySizes{
			{{320, 80}, {480, 120}, {640, 160}, {960, 240}, {1280, 320}}};

		// A time display window's size at one of its sizes and a dp ratio, in the window system's coordinates. They
		// aren't pixels on every system, so the pixels of a window's size give how much a coordinate is.
		ui::Size timeDisplaySize(const ui::Shell& shell, const ui::Window& window, int size, float ratio)
		{
			const ui::Size dp = g_timeDisplaySizes.at(static_cast<size_t>(std::clamp(size, 0, 4)));
			const ui::Rect bounds = shell.bounds(window.id());
			const ui::Size pixels = window.pixelSize();
			const float pixelsPerCoordinate = bounds.width > 0 && pixels.width > 0
				? static_cast<float>(pixels.width) / static_cast<float>(bounds.width)
				: 1.0F;
			const auto coordinates = [&](int length)
			{ return static_cast<int>(std::lround(static_cast<float>(length) * ratio / pixelsPerCoordinate)); };
			return {coordinates(dp.width), coordinates(dp.height)};
		}

		std::string readText(const std::filesystem::path& file)
		{
			const std::ifstream in(file, std::ios::binary);
			std::ostringstream text;
			text << in.rdbuf();
			return text.str();
		}

		// The track list's commands (ui::TrackList::actions, docs/features/track-list.md) and their keys.
		constexpr std::array<ProjectCommand, 55> g_trackCommands{{
			{"track.selectPrevious",
				"Selects the track above the topmost selected track, and its first event while an event is selected "
				"(unless ui.upDownSelectsTracksOnly).",
				"Up"},
			{"track.selectNext",
				"Selects the track below the bottommost selected track, and its first event while an event is "
				"selected (unless ui.upDownSelectsTracksOnly).",
				"Down"},
			{"track.rename", "Renames the first selected track.", "Alt+F2"},
			{"track.removeSelected",
				"Removes the selected tracks, asking first for tracks that aren't empty unless ui.removeTracksWarning "
				"is off.",
				nullptr}, // Shift+Delete, everywhere (setupTrackKeys)
			{"track.duplicateSelected", "Duplicates the selected tracks with their contents.", nullptr},
			// The selected tracks' switches (reference manual pp. 1563-1564).
			{"track.muteSelected", "Mutes the selected tracks, or unmutes them if every one is muted.", "M"},
			{"track.soloSelected", "Solos the selected tracks, or turns their solo off if every one is soloed.", "S"},
			{"track.recordEnableSelected",
				"Record-enables the selected tracks, or turns their record enable off if every one has it on.", "R"},
			{"track.monitorSelected",
				"Turns monitoring on for the selected tracks, or off if every one of them monitors.", nullptr},
			{"track.writeSelected",
				"Turns writing automation on for the selected tracks, or off if every one of them writes.", "W"},
			{"track.disableSelected", "Disables the selected audio, instrument and MIDI tracks.", nullptr},
			{"track.enableSelected", "Enables the selected tracks again.", nullptr},
			{"track.setRecordFolderSelected",
				"Set Record Folder: asks for the folder that recordings of the selected audio tracks go into.",
				nullptr},
			// Render in place and freeze (docs/features/render-in-place.md).
			{"track.freezeSelected",
				"Freezes the selected audio and instrument tracks with the Tail Size of render.freezeTail and the "
				"Include Inserts for Instrument Tracks of render.freezeInserts, or unfreezes them if every one is "
				"frozen, deleting the freeze files as render.deleteFreezeFiles says.",
				nullptr},
			{"track.freezeSelectedSettings",
				"Opens Freeze Channel Options for the selected audio and instrument tracks that aren't frozen, and "
				"freezes them with its Tail Size and Include Inserts for Instrument Tracks (render.freezeTail, "
				"render.freezeInserts); if every one is frozen, opens Unfreeze Channel Options and unfreezes them, "
				"deleting the freeze files or keeping them (render.deleteFreezeFiles).",
				nullptr},
			{"track.renderSelected",
				"Renders in place with the options of the user setting render.options: the selected audio events, "
				"audio parts and MIDI parts, else the selection range, else the selected tracks, on audio and "
				"instrument tracks.",
				nullptr},
			{"track.renderSettings",
				"Opens Render Selection for the selected events and parts or the selection range, else Render Tracks "
				"for the selected tracks, and renders them in place with its options, which it saves in "
				"render.options.",
				nullptr},
			// The chord track (docs/features/chord-track.md).
			{"track.chordsToMidiSelected",
				"Chords to MIDI: a MIDI part of the chord events on the first selected MIDI or instrument track, which "
				"then follows the chord track.",
				nullptr},
			{"track.createChordEventsSelected",
				"Create Chord Events: chord events from the selected audio events and from the MIDI notes of the "
				"selected MIDI parts, with the Create Chord Events dialog's options; with none selected, from those "
				"of the selected tracks. Audio events in audio parts don't count.",
				nullptr},
			{"track.mapToChordTrackSelected",
				"Map to Chord Track: moves the notes of the selected MIDI parts, or with none selected those of the "
				"selected tracks, to the chord track's chords, by the Map to Chord Track dialog's mapping mode.",
				nullptr},
			{"track.assignVoicesSelected",
				"Assign Voices to Notes: moves the notes of the selected MIDI parts, or with none selected those of "
				"the selected tracks, to the voices of the chord track's voicings.",
				nullptr},
			{"track.toggleFolding", "Folds or unfolds the selected folders.", nullptr},
			{"track.foldAll", "Folds every folder.", nullptr},
			{"track.unfoldAll", "Unfolds every folder.", nullptr},
			{"track.flipFolding", "Folds the unfolded folders and unfolds the folded ones.", nullptr},
			{"track.controlsSettings", "Opens the track controls settings dialog.", nullptr},
			// Folder tracks (docs/features/folder-tracks.md).
			{"track.enableSelectedGroupChannels", "Turns on the group channels of the selected folders.", nullptr},
			{"track.disableSelectedGroupChannels", "Turns off the group channels of the selected folders.", nullptr},
			{"track.moveSelectedToNewFolder", "Moves the selected tracks into a new folder.", nullptr},
			{"track.moveSelectedToNewFolderWithGroupChannel",
				"Moves the selected tracks into a new folder with a group channel, which they play through.", nullptr},
			// Automation tracks (docs/features/automation-tracks.md).
			{"track.toggleAutomationSelected",
				"Shows the automation tracks of the selected tracks, or hides them if every one shows them.", nullptr},
			{"track.showUsedAutomation", "Shows the automation tracks with automation on every track.", nullptr},
			{"track.hideAllAutomation", "Hides every automation track.", nullptr},
			// The automation panel's Show options (reference manual p. 893, docs/features/automation-panel.md).
			{"automation.showVolume",
				"Shows the volume automation track on every track and hides the others; with Used Only of the "
				"automation panel (ui.automationPanel's usedOnly) only those with automation.",
				nullptr},
			{"automation.showPan",
				"Shows the pan automation tracks on every track, as automation.showVolume does; repeated, those of the "
				"next set of parameters.",
				nullptr},
			{"automation.showEq",
				"Shows the automation tracks of an equalizer band on every track, as automation.showVolume does; "
				"repeated, those of the next band.",
				nullptr},
			{"automation.showDynamics",
				"Shows the gate's automation tracks on every track, as automation.showVolume does; repeated, the "
				"compressor's, then the limiter's.",
				nullptr},
			{"automation.showSends",
				"Shows the automation tracks of a send on every track, as automation.showVolume does; repeated, those "
				"of the next send.",
				nullptr},
			{"automation.showInserts",
				"Shows the automation tracks of the first eight parameters of the first insert on every track, as "
				"automation.showVolume does; repeated, those of the next eight, then of the next insert.",
				nullptr},
			// Deleting automation, the automation panel's Automation Functions menu (reference manual p. 889,
			// docs/features/automation-panel.md).
			{"automation.deleteAll", "Deletes all automation in the project.", nullptr},
			{"automation.deleteSelectedTracks", "Deletes the automation of the selected tracks.", nullptr},
			{"automation.deleteInRange", "Deletes the automation between the left and right locators on all tracks.",
				nullptr},
			{"automation.selectAllEvents", "Selects every automation point of the selected automation tracks.",
				nullptr},
			{"automation.fillGapsSelectedTracks",
				"Fills the gaps in the automation curves of the selected tracks with the value before each.", nullptr},
			{"automation.fillGapsCurrentValue",
				"Fills the gaps in the automation curves of the selected tracks with their parameters' current values.",
				nullptr},
			{"automation.freezeTrimSelectedTracks",
				"Freezes the trim automation of the selected tracks, which their automation curves then keep.",
				nullptr},
			// Copying automation to other tracks (docs/features/copy-automation.md).
			{"track.copyAutomationAll", "Copies the automation of every track between the locators.", nullptr},
			{"track.copyAutomationSelected", "Copies the automation of the selected tracks between the locators.",
				nullptr},
			{"track.copyAutomationSelectedParameters",
				"Copies the automation of the selected automation tracks between the locators.", nullptr},
			{"track.pasteAutomationAll",
				"Pastes the copied automation onto the tracks it was copied from, between the locators.", nullptr},
			{"track.pasteAutomationSelected",
				"Pastes the copied automation onto the selected tracks, between the locators.", nullptr},
			{"track.pasteAutomationSelectedParameters",
				"Pastes the copied automation onto the selected automation tracks of the same parameters, between the "
				"locators.",
				nullptr},
			// Lanes (docs/features/comping.md).
			{"track.toggleLanesSelected",
				"Shows the lanes of the selected tracks, or hides them if every one shows them.", nullptr},
			{"track.cleanUpLanesSelected",
				"Removes what other takes hide on the lanes of the selected tracks and closes their empty lanes.",
				nullptr},
			{"track.createFromLanesSelected", "Makes a new track of each lane of the selected tracks.", nullptr},
		}};

		// The track version commands (docs/features/track-versions.md), their own key command category as in the
		// reference (manual p. 231).
		constexpr std::array<ProjectCommand, 8> g_trackVersionCommands{{
			{"trackVersions.new", "Gives the selected tracks a new, empty version.", nullptr},
			{"trackVersions.duplicate", "Gives the selected tracks a copy of their active version.", nullptr},
			{"trackVersions.rename", "Names the active version of the selected tracks.", nullptr},
			{"trackVersions.remove", "Deletes the active version of the selected tracks.", nullptr},
			{"trackVersions.selectSameId",
				"Selects the tracks with a version of the ID of the first selected track's active version.", nullptr},
			{"trackVersions.assignCommonId", "Gives the active versions of the selected tracks a common ID.", nullptr},
			{"trackVersions.toLanes", "Puts every version of the selected tracks on lanes of a new version.", nullptr},
			{"trackVersions.fromLanes", "Makes a version of each lane of the selected tracks, or of each selected one.",
				nullptr},
		}};

		void disable(std::vector<ui::SystemMenuItem>& items)
		{
			for (ui::SystemMenuItem& item : items)
			{
				item.enabled = false;
				disable(item.items);
			}
		}
	}

	void AppUi::addInstruments()
	{
		const auto presets = [this](ui::Window& window, uint64_t channel)
		{ openOnce(window, "instrument-presets.rml", m_instrumentPresets, {{"channel", std::to_string(channel)}}); };
		m_lua.addFunction("ui.instrumentPresets",
			[this, presets](const engine::Json& parameters)
			{
				const auto channel = parameters.at("channel").get<uint64_t>();
				const auto window = parameters.at("window").get<ui::WindowId>();
				m_shell.post(
					[this, presets, channel, window]
					{
						if (ui::Window* found = m_shell.find(window))
							presets(*found, channel);
					});
				return engine::Json::object();
			});
		m_lua.addFunction("ui.editInstrument",
			[this](const engine::Json& parameters)
			{
				const auto channel = parameters.at("channel").get<uint64_t>();
				m_shell.post([this, channel] { editInstrument(channel); });
				return engine::Json::object();
			});
		m_docking.add({"instruments", "panel.instruments", "project", "right", [this, presets](Rml::Element& element)
			{
				auto rack = std::make_shared<ui::InstrumentRack>(
					m_binding, m_meters, m_projectReads, m_strings, element,
					[this]
					{
						ui::Window* window = m_docking.windowOf("instruments");
						m_keys.run("project.addInstrumentTrack", engine::Json::object(),
							window != nullptr ? *window : m_main, nullptr);
					},
					[this]
					{
						ui::Window* window = m_docking.windowOf("instruments");
						openOnce(window != nullptr ? *window : m_main, "add-rack-instrument.rml", m_addRack);
					},
					[this](uint64_t channel, bool generic)
					{
						m_shell.post(
							[this, channel, generic]
							{
								if (generic)
									openInstrumentPanel(channel);
								else
									editInstrument(channel);
							});
					},
					[this](uint64_t track)
					{
						m_shell.post(
							[this, track]
							{
								if (m_trackList)
									m_trackList->selectAdded({track}); // the rack may have just added it
							});
					},
					[this](Rml::Element& from, uint64_t track)
					{
						m_shell.post(
							[this, from = from.GetObserverPtr(), track]
							{
								if (m_trackList && from)
									m_trackList->freezeChannelSettings(from.get(), track);
							});
					},
					[this, presets](Rml::Element&, uint64_t channel)
					{
						m_shell.post(
							[this, presets, channel]
							{
								ui::Window* window = m_docking.windowOf("instruments");
								presets(window != nullptr ? *window : m_main, channel);
							});
					});
				m_instrumentRack = rack;
				return rack;
			}});
		// Moving a panel destroys its old view, so do it after the key or menu event has finished.
		for (const bool floating : {false, true})
			m_keys.add({floating ? "window.instruments" : "window.instrumentRack",
				floating ? "Opens the instruments window." : "Shows the instrument rack in the right zone.",
				[this, floating](ui::Window& /*window*/, Rml::Element* /*zone*/)
				{
					m_shell.post(
						[this, floating]
						{
							m_docking.setFloating("instruments", floating);
							m_docking.open("instruments");
						});
				}});
		m_keys.bind({"F11", "window.instrumentRack"});
		// Window > Hide Plug-in Windows and Close All Plug-in Windows (reference manual pp. 566, 983-984): the plug-in
		// windows are the instrument panels and the open plugin editors. Hiding minimizes the panels and hides the
		// editors' windows; the command shows them again while it is checked.
		m_keys.add({"window.hidePluginWindows",
			"Hides the plug-in windows, the instrument panels and plugin editors: minimizes the panels and hides the "
			"editors' windows; while they are hidden (the menu item is checked), shows them again.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/)
			{
				// The menu disables it then, but a key command or a script still runs it: with nothing to hide, the
				// next panel would open with the item checked.
				const auto panels = instrumentPanels();
				if (panels.empty() && m_openPluginEditors.empty())
					return;
				m_pluginWindowsHidden = !m_pluginWindowsHidden;
				for (const auto& panel : panels)
					if (m_pluginWindowsHidden)
						m_shell.minimize(panel.first);
					else
						m_shell.restore(panel.first);
				const std::set<uint64_t> editors = m_openPluginEditors;
				for (const uint64_t slot : editors)
					m_binding.send("plugin.setEditorShown", {{"slot", slot}, {"shown", !m_pluginWindowsHidden}},
						[](const engine::Result&) {});
			}});
		m_keys.checkWhen("window.hidePluginWindows", [this](const engine::Json&) { return m_pluginWindowsHidden; });
		m_keys.add(
			{"window.closePluginWindows", "Closes all plug-in windows: the instrument panels and the plugin editors.",
				[this](ui::Window& /*window*/, Rml::Element* /*zone*/)
				{
					// Not under the event handler of a panel's own menu.
					m_shell.post(
						[this]
						{
							for (const auto& panel : instrumentPanels())
								m_shell.close(panel.first);
							const std::set<uint64_t> editors = m_openPluginEditors;
							for (const uint64_t slot : editors)
								m_binding.send("plugin.closeEditor", {{"slot", slot}}, [](const engine::Result&) {});
						});
				}});
		for (const char* command : {"window.hidePluginWindows", "window.closePluginWindows"})
			m_keys.enableWhen(command, [this](ui::Window&, Rml::Element*)
				{ return !instrumentPanels().empty() || !m_openPluginEditors.empty(); });
		m_keys.add({"project.addInstrumentTrack", "Opens the add track dialog on its Instrument page.",
			[this](ui::Window& window, Rml::Element* /*zone*/)
			{
				std::vector<std::pair<std::string, std::string>> attributes{{"type", "instrument"}};
				if (m_trackList && !m_trackList->selection().empty())
					attributes.emplace_back("below", std::to_string(m_trackList->selection().back()));
				openOnce(window, "add-track.rml", m_addTrack, attributes);
			}});
	}

	std::vector<std::pair<ui::WindowId, Rml::ElementDocument*>> AppUi::instrumentPanels()
	{
		std::vector<std::pair<ui::WindowId, Rml::ElementDocument*>> panels;
		for (const ui::Window* window : m_shell.windows())
			for (int index = 0; index < window->context().GetNumDocuments(); ++index)
				if (Rml::ElementDocument* document = window->context().GetDocument(index);
					document->GetId() == "instrument-panel")
					panels.emplace_back(window->id(), document);
		return panels;
	}

	void AppUi::openInstrumentPanel(uint64_t channel)
	{
		for (const auto& [window, document] : instrumentPanels())
			if (document->GetAttribute<uint64_t>("channel", 0) == channel)
			{
				m_shell.raise(window);
				return;
			}
		ui::WindowSpec spec;
		spec.title = m_strings.text("instrumentPanel.title");
		spec.size = {440, 360};
		spec.hidden = m_hidden;
		const ui::Window& window = m_shell.open(spec);
		Rml::ElementDocument* document =
			window.context().LoadDocument((m_resources / "ui" / "instrument-panel.rml").generic_u8string());
		if (document == nullptr)
		{
			m_shell.close(window.id());
			throw std::runtime_error("cannot load the instrument control panel");
		}
		document->SetAttribute("channel", std::to_string(channel));
		document->SetAttribute("window", std::to_string(window.id()));
		if (m_eventDisplay != nullptr && m_eventDisplay->project().is_object())
			for (const engine::Json& track : m_eventDisplay->project().value("tracks", engine::Json::array()))
				if (Rml::Element* place = document->GetElementById("instrument-modulation");
					place != nullptr && track.value("channel", uint64_t{0}) == channel)
					m_instrumentModulation[window.id()] =
						std::make_unique<ui::ModulationConnections>(m_binding, m_strings, *place, modulatorActions(),
							track.at("id").get<uint64_t>(), channel, engine::Json{{"type", "instrument"}});
		if (Rml::Element* received = document->GetElementById("instrument-received"))
			received->SetAttribute("channel", std::to_string(channel));
		document->Show();
		if (!m_panelLights)
			m_panelLights.emplace(m_meters, m_binding,
				[this]
				{
					Rml::ElementList lights;
					for (const auto& panel : instrumentPanels())
						lights.push_back(panel.second->GetElementById("instrument-received"));
					lights.erase(std::remove(lights.begin(), lights.end(), nullptr), lights.end());
					return lights;
				});
	}

	ui::ModulatorActions AppUi::modulatorActions()
	{
		// Each later in the step: the click may be in a window or panel that it closes or makes anew.
		ui::ModulatorActions actions;
		actions.openModulator = [this](uint64_t track, uint64_t modulator)
		{ m_shell.post([this, track, modulator] { openModulatorPanel(track, modulator); }); };
		actions.openEffect = [this](uint64_t track, uint64_t slot)
		{ m_shell.post([this, track, slot] { openEffectPanel(track, slot); }); };
		actions.openInstrument = [this](uint64_t channel)
		{ m_shell.post([this, channel] { editInstrument(channel); }); };
		actions.editChannel = [this](uint64_t track) { m_shell.post([this, track] { openChannelSettings(track); }); };
		actions.showModulators = [this](uint64_t track)
		{
			m_shell.post(
				[this, track]
				{
					m_docking.open("modulators");
					// The tab follows the selection. If another track is pinned, that one's stay (p. 1073).
					const std::shared_ptr<ui::ModulatorsPanel> panel = m_modulators.lock();
					if (m_trackList == nullptr || (panel != nullptr && panel->pinned()))
						return;
					const std::vector<uint64_t> selected = m_trackList->selection();
					if (selected.empty() || selected.front() != track)
						m_trackList->select({track});
				});
		};
		actions.moveModulators = [this](bool window)
		{
			m_shell.post(
				[this, window]
				{
					m_docking.setFloating("modulators", window);
					m_docking.open("modulators");
				});
		};
		return actions;
	}

	void AppUi::openEffectPanel(uint64_t track, uint64_t slot)
	{
		const engine::Json slots = m_eventDisplay == nullptr || !m_eventDisplay->project().is_object()
			? engine::Json::array()
			: m_eventDisplay->project().value("slots", engine::Json::array());
		for (const engine::Json& each : slots)
			if (each.value("id", uint64_t{0}) == slot)
			{
				if (engine::isPluginId(each.value("plugin", std::string())))
					openEditor(slot, track);
				else
					openGenericPanel(slot, track);
				return;
			}
	}

	void AppUi::openModulatorPanel(uint64_t track, uint64_t modulator)
	{
		for (const auto& [id, panel] : m_modulatorPanels)
			if (panel.first == modulator && m_shell.find(id) != nullptr)
			{
				m_shell.raise(id);
				return;
			}
		ui::WindowSpec spec;
		spec.title = m_strings.text("modulatorPanel.title");
		spec.size = {440, 480};
		spec.hidden = m_hidden;
		const ui::Window& window = m_shell.open(spec);
		Rml::ElementDocument* document =
			window.context().LoadDocument((m_resources / "ui" / "modulator-panel.rml").generic_u8string());
		Rml::Element* root = document != nullptr ? document->GetElementById("modulator-panel-content") : nullptr;
		if (root == nullptr)
		{
			m_shell.close(window.id());
			throw std::runtime_error("cannot load the modulator control panel");
		}
		m_modulatorPanels[window.id()] = {modulator,
			std::make_unique<ui::ModulatorsPanel>(
				m_binding, m_strings, m_meters, *root, modulatorActions(), true, track, modulator)};
		document->Show();
	}

	void AppUi::updateModulators(uint64_t track)
	{
		const auto update = [this, track](ui::ModulatorsPanel& panel)
		{ panel.update(track, m_eventDisplay->project(), m_eventDisplay->loads(), m_eventDisplay->read()); };
		if (const std::shared_ptr<ui::ModulatorsPanel> modulators = m_modulators.lock())
			update(*modulators);
		for (auto each = m_modulatorPanels.begin(); each != m_modulatorPanels.end();)
		{
			const bool open = m_shell.find(each->first) != nullptr;
			if (open && !each->second.second->gone())
			{
				update(*each->second.second);
				++each;
				continue;
			}
			if (open)
				m_shell.post([this, window = each->first] { m_shell.close(window); });
			each = m_modulatorPanels.erase(each);
		}
		for (auto each = m_instrumentModulation.begin(); each != m_instrumentModulation.end();)
			each = m_shell.find(each->first) != nullptr ? std::next(each) : m_instrumentModulation.erase(each);
	}

	bool AppUi::isHostedInstrument(uint64_t channel) const
	{
		if (m_eventDisplay == nullptr || !m_eventDisplay->project().is_object())
			return false;
		for (const engine::Json& each : m_eventDisplay->project().value("channels", engine::Json::array()))
			if (each.value("id", uint64_t{0}) == channel)
				return engine::isPluginId(each.value("instrument", std::string()));
		return false;
	}

	void AppUi::editInstrument(uint64_t channel)
	{
		if (!isHostedInstrument(channel))
		{
			openInstrumentPanel(channel);
			return;
		}
		openEditor(channel, 0);
	}

	void AppUi::openGenericPanel(uint64_t slot, uint64_t effectOf)
	{
		if (effectOf == 0)
			openInstrumentPanel(slot);
		else
			openChannelSettings(effectOf)->openInsertPanel(slot);
	}

	void AppUi::openEditor(uint64_t slot, uint64_t effectOf)
	{
		m_binding.send("plugin.openEditor", {{"slot", slot}},
			[this, slot, effectOf](const engine::Result& result)
			{
				if (!result.ok())
				{
					openGenericPanel(slot, effectOf);
					return;
				}
				const uint64_t job = result.value.at("job").at("id").get<uint64_t>();
				m_editorJobs[job] = {slot, effectOf};
				// The job may have ended before this came: job.get tells.
				m_binding.send("job.get", {{"job", job}},
					[this](const engine::Result& state)
					{
						if (state.ok() && state.value.at("job").at("state") != "running")
							editorJobEnded(state.value.at("job"));
					});
			});
	}

	void AppUi::editorJobEnded(const engine::Json& job)
	{
		const auto found = m_editorJobs.find(job.at("id").get<uint64_t>());
		if (found == m_editorJobs.end())
			return;
		const auto [slot, effectOf] = found->second;
		m_editorJobs.erase(found);
		// The hosted plugin has no editor, or it can't open: the generic control panel has its parameters.
		if (job.at("state") != "done")
		{
			openGenericPanel(slot, effectOf);
			return;
		}
		// An editor that Window > Hide Plug-in Windows hid is still open, so opening it was a no-op: show it.
		const engine::Json& result = job.at("result");
		if (result.is_object() && !result.value("shown", true))
			m_binding.send("plugin.setEditorShown", {{"slot", slot}, {"shown", true}}, [](const engine::Result&) {});
	}

	void AppUi::showPluginHostMenu(const engine::Json& data)
	{
		if (m_pluginHostMenu)
			closePluginHostMenu(true);
		const uint64_t slot = data.at("slot").get<uint64_t>();
		const auto popup = static_cast<uint32_t>(data.at("popup").get<uint64_t>());
		const int localX = data.at("x").get<int>();
		const int localY = data.at("y").get<int>();
		int pointX = localX;
		int pointY = localY;
		bool placed = false;
		if (const auto found = m_pluginEditorHeaders.find(slot); found != m_pluginEditorHeaders.end() &&
			found->second.frame && found->second.width > 0 && found->second.height > 0)
		{
			const ui::Rect frame = found->second.frame.value_or(ui::Rect{});
			const int border = std::max(0, (frame.width - found->second.width) / 2);
			pointX = frame.x + border + localX;
			pointY = frame.y + frame.height - found->second.height - border + localY;
			placed = true;
		}
		if (!placed)
		{
			float mouseX = 0.0F;
			float mouseY = 0.0F;
			if (SDL_GetGlobalMouseState(&mouseX, &mouseY) != 0)
			{
				pointX = static_cast<int>(std::lround(mouseX));
				pointY = static_cast<int>(std::lround(mouseY));
			}
			else
			{
				const ui::Rect main = m_shell.bounds(m_main.id());
				pointX = main.x + (main.width / 2);
				pointY = main.y + (main.height / 2);
			}
		}
		const std::vector<ui::Display> displays = m_shell.displays();
		const ui::Display* display = ui::displayOf(ui::Rect{pointX, pointY, 1, 1}, displays);
		const float scale = (display != nullptr ? display->scale : 1.0F) * m_shell.uiScale();
		ui::WindowSpec spec;
		spec.title = m_strings.text("inserts.remoteControlEditor");
		spec.bounds = ui::Rect{pointX, pointY, std::max(1, static_cast<int>(std::lround(360.0F * scale))),
			std::max(1, static_cast<int>(std::lround(420.0F * scale)))};
		spec.place = false;
		spec.borderless = true;
		spec.utility = true;
		spec.focusable = false;
		spec.frameLayer = true;
		spec.hidden = m_hidden;
		const ui::Window& window = m_shell.open(spec);
		const ui::WindowId windowId = window.id();
		Rml::ElementDocument* document =
			window.context().LoadDocument((m_resources / "ui" / "plugin-host-menu.rml").generic_u8string());
		Rml::Element* menu = document != nullptr ? document->GetElementById("plugin-host-menu") : nullptr;
		if (document == nullptr || menu == nullptr)
		{
			if (document != nullptr)
				document->Close();
			m_shell.close(windowId);
			return;
		}
		size_t index = 0;
		menu->SetInnerRML(hostMenuItemsRml(m_strings, data.at("items"), index));
		auto listener = std::make_unique<HostMenuListener>(
			[this, slot, popup, windowId](bool plugin, uint32_t action)
			{
				m_shell.post(
					[this, slot, popup, plugin, action, windowId]
					{
						if (!m_pluginHostMenu || m_pluginHostMenu->window != windowId ||
							m_pluginHostMenu->slot != slot || m_pluginHostMenu->popup != popup)
							return;
						m_binding.send("plugin.hostMenuChoose",
							{{"slot", slot}, {"popup", popup}, {"plugin", plugin}, {"action", action}},
							[](const engine::Result&) {});
						closePluginHostMenu(false);
					});
			});
		menu->AddEventListener(Rml::EventId::Click, listener.get());
		document->Show();
		ui::openMenu(*menu, Rml::Vector2f(0.0F, 0.0F));
		document->UpdateDocument();
		const Rml::Vector2f menuSize = menu->GetBox().GetSize(Rml::BoxArea::Border);
		float submenuWidth = 0.0F;
		Rml::ElementList submenus;
		menu->QuerySelectorAll(submenus, "menuitem > menu");
		if (!submenus.empty())
		{
			for (Rml::Element* submenu : submenus)
				submenu->SetClass("open", true);
			document->UpdateDocument();
			for (Rml::Element* submenu : submenus)
				if (submenu->IsVisible())
					submenuWidth = std::max(submenuWidth, submenu->GetBox().GetSize(Rml::BoxArea::Border).x);
			for (Rml::Element* submenu : submenus)
				submenu->SetClass("open", false);
			document->UpdateDocument();
			const float dp = window.dpRatio();
			submenuWidth = std::min(submenuWidth, 400.0F * dp);
			if (submenuWidth < 60.0F * dp)
				submenuWidth = 220.0F * dp;
		}
		int width = static_cast<int>(std::ceil(menuSize.x + submenuWidth));
		int height = static_cast<int>(std::ceil(menuSize.y));
		int x = pointX;
		int y = pointY;
		if (display != nullptr)
		{
			const ui::Rect& usable = display->usable;
			width = std::min(width, std::max(1, usable.width));
			height = std::min(height, std::max(1, usable.height));
			x = std::clamp(x, usable.x, usable.x + std::max(0, usable.width - width));
			y = std::clamp(y, usable.y, usable.y + std::max(0, usable.height - height));
		}
		m_shell.setBounds(windowId, ui::Rect{x, y, std::max(1, width), std::max(1, height)}, false);
		document->UpdateDocument();
		ui::openMenu(*menu, Rml::Vector2f(0.0F, 0.0F));
		m_pluginHostMenu = std::make_unique<HostMenuState>();
		m_pluginHostMenu->window = windowId;
		m_pluginHostMenu->slot = slot;
		m_pluginHostMenu->popup = popup;
		m_pluginHostMenu->menu = menu->GetObserverPtr();
		m_pluginHostMenu->listener = std::move(listener);
	}

	void AppUi::closePluginHostMenu(bool informEngine)
	{
		if (!m_pluginHostMenu)
			return;
		const std::unique_ptr<HostMenuState> state = std::move(m_pluginHostMenu);
		if (state->menu && state->listener)
			state->menu->RemoveEventListener(Rml::EventId::Click, state->listener.get());
		if (state->window != 0 && m_shell.find(state->window) != nullptr)
			m_shell.close(state->window);
		if (informEngine)
			m_binding.send(
				"plugin.hostMenuClose", {{"slot", state->slot}, {"popup", state->popup}}, [](const engine::Result&) {});
	}

	ui::Rect AppUi::pluginEditorHeaderBounds(const ui::Rect& frame) const
	{
		const std::vector<ui::Display> displays = m_shell.displays();
		const ui::Display* display = ui::displayOf(frame, displays);
		const float scale = (display != nullptr ? display->scale : 1.0F) * m_shell.uiScale();
		const int height = std::max(1, static_cast<int>(std::lround(32.0F * scale)));
		const int width = std::max(frame.width, 1);
		const int x = frame.x;
		int y = frame.y - height;
		if (display != nullptr && y < display->bounds.y)
			y = frame.y + frame.height; // no room above it: below the frame
		return {x, y, width, height};
	}

	void AppUi::updateEditorOwner()
	{
		for (const ui::WindowId window : {m_windows.focusedWindow(), m_editorOwner.first, m_main.id()})
		{
			std::string handle = m_windows.exportedHandle(window);
			if (handle.empty())
				continue; // it has none (yet) or is gone, or no window has the focus
			if (handle != m_editorOwner.second)
			{
				m_binding.send("plugin.setEditorOwner", {{"window", handle}}, [](const engine::Result&) {});
				m_editorOwner = {window, std::move(handle)};
			}
			return;
		}
	}

	void AppUi::updateEditorSuspension()
	{
		// While another program has the focus, the window that had it last counts.
		if (const ui::WindowId focused = m_windows.focusedWindow(); m_shell.find(focused) != nullptr)
			m_focusedWindow = focused;
		else if (m_shell.find(m_focusedWindow) == nullptr)
			m_focusedWindow = m_main.id();
		bool suspended = m_soloRecordFollowFocus && m_focusedWindow == m_main.id();
		for (const Rml::Element* element = suspended ? m_main.context().GetFocusElement() : nullptr;
			element != nullptr && suspended; element = element->GetParentNode())
		{
			if (element->GetTagName() == "menu" || element->GetTagName() == "menubar")
				return; // a menu has the focus for a moment: Transport > Record from an editor records into it
			suspended =
				element->GetId() != "lower-zone" && element->GetAttribute<Rml::String>("focuszone", "") != "inPlace";
		}
		if (suspended == m_editorsSuspended)
			return;
		m_editorsSuspended = suspended;
		m_binding.send("editor.suspend", {{"suspended", suspended}});
	}

	void AppUi::updatePluginEditorHeader(uint64_t slot)
	{
		const auto found = m_pluginEditorHeaders.find(slot);
		if (found == m_pluginEditorHeaders.end())
			return;
		PluginEditorHeader& header = found->second;
		// On native Wayland no window can be glued to another one, and no process knows where the frame is: the header
		// is a window with a title bar of its own there, in front of GNUbase's as the frame is.
		const bool glued = m_windows.windowPositionsKnown();
		const bool wanted = m_openPluginEditors.count(slot) != 0 && header.shown && !header.floating &&
			(!glued || (header.frame.has_value() && header.frame->width > 0 && header.frame->height > 0));
		if (!wanted)
		{
			if (header.window != 0)
			{
				if (m_shell.find(header.window) != nullptr)
					m_shell.close(header.window);
				header.window = 0;
			}
			// No menu of a closed window is open any more: the next one opens at the header's own bounds, not at the
			// bounds a menu grew the last one to.
			header.normal.reset();
			header.bottom = 0.0F;
			return;
		}
		const std::optional<ui::Rect> bounds =
			glued ? std::optional(pluginEditorHeaderBounds(*header.frame)) : std::nullopt;
		if (header.window != 0 && m_shell.find(header.window) == nullptr)
		{
			header.window = 0; // the user closed it, and the menu that was open with it
			header.normal.reset();
			header.bottom = 0.0F;
		}
		if (header.window == 0)
		{
			ui::WindowSpec spec;
			spec.title = m_strings.text("pluginHeader.title");
			spec.bounds = bounds;
			spec.size = {720, 32};
			spec.place = false;
			spec.borderless = glued;
			spec.utility = true;
			spec.focusable = false;
			spec.frameLayer = true;
			if (!glued && !header.name.empty())
				spec.title = header.name;
			spec.hidden = m_hidden;
			const ui::Window& window = m_shell.open(spec);
			Rml::ElementDocument* document =
				window.context().LoadDocument((m_resources / "ui" / "plugin-editor-header.rml").generic_u8string());
			if (document == nullptr)
			{
				m_shell.close(window.id());
				return;
			}
			document->SetAttribute("slot", std::to_string(slot));
			document->SetAttribute("window", std::to_string(window.id()));
			document->AddEventListener(m_menuOpenEvent, m_headerMenus.get());
			document->Show();
			header.window = window.id();
			return;
		}
		if (!bounds)
			return;
		// A menu that grew the window keeps it grown while it is open, and the frame may move meanwhile: the window
		// follows it, with the room the menu asked for.
		ui::Rect shown{*bounds};
		const ui::Window* window = m_shell.find(header.window);
		if (header.normal && window != nullptr)
		{
			header.normal = *bounds;
			shown = pluginEditorHeaderMenuBounds(*bounds, header.bottom, window->context().GetDimensions().y);
		}
		const ui::Rect current = m_shell.bounds(header.window);
		if (!(current == shown))
			m_shell.setBounds(header.window, shown, false);
	}

	// The bounds a header's window needs for a menu whose bottom is bottom dp high, from the header's bounds without
	// it: it grows down, as far as its monitor's usable area goes, and up for the rest. The menu opens where it would
	// have: the window's pixels keep their place in it.
	ui::Rect AppUi::pluginEditorHeaderMenuBounds(const ui::Rect& normal, float bottom, int pixels) const
	{
		if (pixels <= 0 || normal.height <= 0 || bottom <= static_cast<float>(pixels))
			return normal;
		ui::Rect grown = normal;
		grown.height =
			static_cast<int>(std::ceil(bottom * static_cast<float>(normal.height) / static_cast<float>(pixels)));
		const std::vector<ui::Display> displays = m_shell.displays();
		if (const ui::Display* display = ui::displayOf(normal, displays))
		{
			const ui::Rect& usable = display->usable;
			grown.height = std::min(grown.height, usable.height);
			grown.y = std::max(usable.y, std::min(normal.y, usable.y + usable.height - grown.height));
		}
		return grown;
	}

	// A menu that opens in a header's window, 32 dp high, gets the room it needs (#69), as a menu in a floating strip's
	// window does (#2443): the window grows, and gets its bounds back once no menu is open in it (the step's
	// afterUpdate, which also takes the bounds back from a header the user has closed meanwhile).
	void AppUi::growPluginEditorHeader(Rml::ElementDocument& document, float bottom)
	{
		const auto id = document.GetAttribute<uint64_t>("window", 0);
		const ui::Window* window = m_shell.find(static_cast<ui::WindowId>(id));
		if (window == nullptr)
			return;
		const auto found = std::find_if(m_pluginEditorHeaders.begin(), m_pluginEditorHeaders.end(),
			[id](const std::pair<const uint64_t, PluginEditorHeader>& entry) { return entry.second.window == id; });
		if (found == m_pluginEditorHeaders.end())
			return;
		PluginEditorHeader& header = found->second;
		const ui::Rect bounds = m_shell.bounds(header.window);
		const ui::Rect grown = pluginEditorHeaderMenuBounds(bounds, bottom, window->context().GetDimensions().y);
		if (grown == bounds)
			return;
		header.bottom = bottom;
		// The bounds without a menu, which a second menu that opens before the step's afterUpdate gave them back keeps:
		// they are not the grown ones, which would leave the header that tall over the editor.
		if (!header.normal)
			header.normal = bounds;
		m_shell.setBounds(header.window, grown, false);
	}

	// The header never has the keyboard focus, so a click into the editor or another window reaches none of its
	// elements, where it would close an open menu as a click outside the menu does (#69): a press in another window of
	// GNUbase's, whose id pressed names, or in the editor's frame of its host process, which leaves pressed 0, closes
	// the menus a header has open, as if it had landed outside them.
	void AppUi::closePluginEditorHeaderMenus(ui::WindowId pressed)
	{
		for (const auto& [slot, header] : m_pluginEditorHeaders)
		{
			ui::Window* shown = header.window != 0 && header.window != pressed ? m_shell.find(header.window) : nullptr;
			if (shown == nullptr || shown->context().GetNumDocuments() == 0)
				continue;
			Rml::ElementDocument* document = shown->context().GetDocument(0);
			Rml::ElementList open;
			document->QuerySelectorAll(open, "menu.open");
			if (open.empty())
				continue;
			document->DispatchEvent(Rml::EventId::Mousedown, Rml::Dictionary());
			// The window gets its bounds back in the step's afterUpdate, which needs it to draw: no input reaches the
			// header's own window, whose menu closing changes nothing the press draws.
			shown->requestRender();
		}
	}

	void AppUi::editorKey(const engine::Json& data)
	{
		const uint32_t modifiers = data.at("modifiers").get<uint32_t>();
		int rmlModifiers = 0;
		if ((modifiers & 1) != 0)
			rmlModifiers |= Rml::Input::KM_SHIFT;
		if ((modifiers & 2) != 0)
			rmlModifiers |= Rml::Input::KM_CTRL;
		if ((modifiers & 4) != 0)
			rmlModifiers |= Rml::Input::KM_ALT;
		if ((modifiers & 8) != 0)
			rmlModifiers |= Rml::Input::KM_META;
		const ui::KeyPress keys = ui::editorKeyPress(data.at("scancode").get<uint32_t>(),
			data.at("character").get<uint32_t>(), rmlModifiers, data.at("repeat").get<bool>());
		if (data.at("down").get<bool>())
			m_keys.press(m_main, keys);
		else
			m_keys.released(keys);
	}

	AppUi::AppUi(engine::Engine& engine, const std::filesystem::path& resources, const ui::WindowSpec& main,
		std::ostream& output, int msaaSamples, bool pseudoLocalized)
		: m_scriptOutput(output), m_renderer(m_windows, msaaSamples), m_strings(resources / "strings/en.json"),
		  m_lua(engine, scripting::Trust::Trusted, m_luaOutput), m_rmlui(m_windows),
		  m_themes(fontsAndThemes(resources)), m_shell(withIcon(m_windows, resources), m_renderer),
		  m_settings(engine, m_shell, m_themes),
		  m_binding(
			  engine, [this] { m_shell.wake(); }, [this] { m_shell.requestRender(); }),
		  m_keys(engine, m_binding), m_contextHelp(m_keys), m_meters(engine, m_binding), m_main(m_shell.open(main)),
		  m_docking(engine, m_binding, m_shell, m_strings, resources / "ui" / "panel-window.rml", main.hidden),
		  m_engine(engine), m_resources(resources), m_hidden(main.hidden),
		  m_history(m_binding.on("history.changed",
			  [this](const engine::Event& event)
			  {
				  const auto position = event.data.at("position").get<size_t>();
				  m_canUndo = position > 0;
				  m_canRedo = position < event.data.at("steps").get<size_t>();
			  })),
		  m_projectReset(m_binding.on("project.reset",
			  [this](const engine::Event&)
			  {
				  for (const Rml::ObserverPtr<Rml::Element>& open : m_projectDialogs)
					  if (auto* document = dynamic_cast<Rml::ElementDocument*>(open.get());
						  document != nullptr && document->GetParentNode() != nullptr)
						  document->Close();
				  m_projectDialogs.clear();
				  ++m_resets;
				  m_pluginsTried = false;
				  m_openPluginEditors.clear();
				  std::vector<ui::WindowId> headers;
				  for (const auto& [slot, header] :
					  std::exchange(m_pluginEditorHeaders, std::map<uint64_t, PluginEditorHeader>{}))
					  if (header.window != 0)
						  headers.push_back(header.window);
				  m_editorJobs.clear();
				  m_pluginWindowsHidden = false;
				  // The modulators' control panels go with their project. Later in the step: they listen to this event.
				  m_shell.post(
					  [this, headers = std::move(headers)]
					  {
						  for (const auto& panel : std::exchange(m_modulatorPanels, {}))
							  if (m_shell.find(panel.first) != nullptr)
								  m_shell.close(panel.first);
						  // So does the Remote Control Editor's window: ids start again in every project, so its
						  // slot may hold another plug-in now, and Apply would save the layouts it shows for
						  // that one.
						  if (m_shell.find(m_remoteControlEditorWindow) != nullptr)
							  m_shell.close(m_remoteControlEditorWindow);
						  m_remoteEditor.reset();
						  for (const ui::WindowId header : headers)
							  if (m_shell.find(header) != nullptr)
								  m_shell.close(header);
						  closePluginHostMenu(false);
					  });
				  showMissingFiles();
				  showMissingPorts();
			  })),
		  m_pluginFailedEvent(
			  m_binding.on("plugin.failed", [this](const engine::Event& event) { showPluginFailed(event.data); })),
		  m_pluginRecoveredEvent(m_binding.on(
			  "plugin.recovered", [this](const engine::Event& event) { pluginReloaded(event.data, true); })),
		  m_pluginReloadFailedEvent(m_binding.on(
			  "plugin.reloadFailed", [this](const engine::Event& event) { pluginReloaded(event.data, false); })),
		  m_audioFallbackEvent(m_binding.on("audio.fallback", [this](const engine::Event& event)
			  { showAudioFallback(event.data.at("failed"), event.data.at("device")); })),
		  m_pluginEditorOpened(m_binding.on("plugin.editorOpened",
			  [this](const engine::Event& event)
			  {
				  const engine::Json& data = event.data;
				  const uint64_t slot = data.at("slot").get<uint64_t>();
				  m_openPluginEditors.insert(slot);
				  PluginEditorHeader& header = m_pluginEditorHeaders[slot];
				  header.name = data.value("name", std::string());
				  header.floating = data.value("floating", false);
				  header.shown = data.value("shown", true);
				  // On X11 the window manager may place the frame later, and plugin.editorFrame may come first.
				  if (const std::optional<ui::Rect> frame = editorFrameOf(data))
					  header.frame = frame;
				  header.width = data.value("width", 0);
				  header.height = data.value("height", 0);
				  m_shell.post([this, slot] { updatePluginEditorHeader(slot); });
			  })),
		  m_pluginEditorClosed(m_binding.on("plugin.editorClosed",
			  [this](const engine::Event& event)
			  {
				  const uint64_t slot = event.data.at("slot").get<uint64_t>();
				  m_openPluginEditors.erase(slot);
				  ui::WindowId window = 0;
				  if (const auto found = m_pluginEditorHeaders.find(slot); found != m_pluginEditorHeaders.end())
				  {
					  window = found->second.window;
					  m_pluginEditorHeaders.erase(found);
				  }
				  m_shell.post(
					  [this, window]
					  {
						  if (window != 0 && m_shell.find(window) != nullptr)
							  m_shell.close(window);
					  });
			  })),
		  m_pluginEditorShown(m_binding.on("plugin.editorShown",
			  [this](const engine::Event& event)
			  {
				  const uint64_t slot = event.data.at("slot").get<uint64_t>();
				  if (const auto found = m_pluginEditorHeaders.find(slot); found != m_pluginEditorHeaders.end())
					  found->second.shown = true;
				  m_shell.post([this, slot] { updatePluginEditorHeader(slot); });
			  })),
		  m_pluginEditorHidden(m_binding.on("plugin.editorHidden",
			  [this](const engine::Event& event)
			  {
				  const uint64_t slot = event.data.at("slot").get<uint64_t>();
				  if (const auto found = m_pluginEditorHeaders.find(slot); found != m_pluginEditorHeaders.end())
					  found->second.shown = false;
				  m_shell.post([this, slot] { updatePluginEditorHeader(slot); });
			  })),
		  m_pluginEditorFrame(m_binding.on("plugin.editorFrame",
			  [this](const engine::Event& event)
			  {
				  const uint64_t slot = event.data.at("slot").get<uint64_t>();
				  if (const std::optional<ui::Rect> frame = editorFrameOf(event.data))
					  m_pluginEditorHeaders[slot].frame = frame;
				  m_shell.post([this, slot] { updatePluginEditorHeader(slot); });
			  })),
		  m_pluginEditorPressed(m_binding.on("plugin.editorPressed",
			  [this](const engine::Event&)
			  {
				  // Not under the input that reached the header, whose document a press in a menu closes.
				  m_shell.post(
					  [this]
					  {
						  closePluginEditorHeaderMenus(0);
						  closePluginHostMenu(true);
					  });
			  })),
		  m_extensionEditorPressed(m_binding.on("extension.editorPressed",
			  [this](const engine::Event&)
			  {
				  m_shell.post(
					  [this]
					  {
						  closePluginEditorHeaderMenus(0);
						  raiseExtension();
					  });
			  })),
		  m_pluginEditorKey(
			  m_binding.on("plugin.editorKey", [this](const engine::Event& event) { editorKey(event.data); })),
		  m_pluginEditorResized(m_binding.on("plugin.editorResized",
			  [this](const engine::Event& event)
			  {
				  const uint64_t slot = event.data.at("slot").get<uint64_t>();
				  if (const auto found = m_pluginEditorHeaders.find(slot); found != m_pluginEditorHeaders.end())
				  {
					  found->second.width = event.data.value("width", 0);
					  found->second.height = event.data.value("height", 0);
				  }
			  })),
		  m_pluginHostMenuOpened(m_binding.on("plugin.hostMenu",
			  [this](const engine::Event& event)
			  {
				  const engine::Json data = event.data;
				  m_shell.post([this, data] { showPluginHostMenu(data); });
			  })),
		  m_pluginHostMenuClosed(m_binding.on("plugin.hostMenuClosed",
			  [this](const engine::Event& event)
			  {
				  const uint64_t slot = event.data.at("slot").get<uint64_t>();
				  const auto popup = static_cast<uint32_t>(event.data.at("popup").get<uint64_t>());
				  m_shell.post(
					  [this, slot, popup]
					  {
						  if (m_pluginHostMenu && m_pluginHostMenu->slot == slot && m_pluginHostMenu->popup == popup)
							  closePluginHostMenu(false);
					  });
			  })),
		  m_remoteControlEditorOpen(m_binding.on("remoteControlEditor.open",
			  [this](const engine::Event& event)
			  {
				  const uint64_t slot = event.data.at("slot").get<uint64_t>();
				  m_shell.post([this, slot] { openRemoteControlEditor(slot); });
			  })),
		  m_editInstrumentJobFinished(m_binding.on(
			  "job.finished", [this](const engine::Event& event) { editorJobEnded(event.data.at("job")); })),
		  m_audioChangedEvent(
			  m_binding.on("audio.changed", [this](const engine::Event& event) { followAudioDevice(event.data); })),
		  m_externalEffectMeasuring(m_binding.on("externalEffect.measuring",
			  [this](const engine::Event& event)
			  {
				  const std::string device = event.data.value("midiDevice", std::string());
				  if (device.empty())
					  return;
				  m_shell.post(
					  [this, device]
					  {
						  const engine::Result settings =
							  engine::Client(m_engine).call("settings.get", {{"key", "midi.devices"}});
						  if (!settings.ok())
							  return;
						  const engine::Json& devices = settings.value.at("value");
						  if (devices.is_object() && devices.contains(device))
							  openDevicePanel(device);
					  });
			  })),
		  m_files(m_keys, m_binding, m_meters, m_shell, m_strings, resources / "ui"),
		  m_pluginProblems(m_binding, m_strings, [this] { showPluginProblems(); })
	{
		chooseLanguage(resources / "strings");
		m_strings.setPseudoLocalized(pseudoLocalized);
		m_files.setProjectSetupOpener([this](ui::Window& window) { openSettingsDialog(window, "projectSetup"); });
		m_files.onStartScreenLeft(
			[this]
			{
				// Once the start screen is gone.
				m_shell.post(
					[this]
					{
						if (m_askPortsLater)
							showMissingPorts();
					});
			});
		m_files.takeDrops();
		ui::registerLocalization(m_rmlui, m_strings);
		ui::registerWidgets(m_rmlui, m_strings, &m_keys);
		m_rmlui.loadCursors(resources / "cursors");
		m_headerMenus = std::make_unique<HeaderMenu>(
			[this](Rml::ElementDocument& document, float bottom) { growPluginEditorHeader(document, bottom); });
		initLua(m_lua, m_shell);
		addLocalizationFunctions();
		setupShellHooks();
		setupTempoKeys();
		setupPanels();
		setupFileCommands();
		setupTrackCommands();
		setupProjectCommands();
		setupTrackKeys();
		setupTransportKeys();
		addScripts();
		addKeyCommandsDialog();
		addSettingsWindow();
		addWorkspaces();
		addAutomationCommands();
		m_joystickInput = std::make_unique<ui::JoystickInput>(
			[this](const std::vector<ui::JoystickDeviceInfo>& devices)
			{
				engine::Json list = engine::Json::array();
				for (const ui::JoystickDeviceInfo& device : devices)
					list.push_back({{"id", device.id}, {"name", device.name}});
				m_binding.sendState("joystick.devices", {{"devices", std::move(list)}});
			},
			[this](const std::string& device, double pan, double front, bool trigger)
			{
				m_binding.send(
					"joystick.input", {{"device", device}, {"pan", pan}, {"front", front}, {"trigger", trigger}});
			});
		// The windowed app opens the audio device before the UI exists, so a fallback at startup has no audio.fallback
		// event for the binding to hear: show what audio.get says failed, if anything.
		m_binding.send("audio.get", engine::Json::object(),
			[this](const engine::Result& result)
			{
				if (!result.ok())
					return;
				followAudioDevice(result.value);
				if (result.value.at("failed").is_object())
					showAudioFallback(result.value.at("failed"), result.value.at("device"));
			});
	}

	void AppUi::setupShellHooks()
	{
		m_shell.eachStep(
			[this]
			{
				bool scripted = false;
				if (const std::optional<std::string> error = m_lua.dispatchEvents(&scripted))
					logging::warning("A Lua event handler of the UI failed: {}", *error);
				if (scripted)
					m_shell.requestRender(); // what documents' gnubase.on handlers changed, wherever it shows
				bool follows = m_binding.update();
				if (m_joystickInput)
					m_joystickInput->poll();
				for (auto it = m_audioFunctions.begin(); it != m_audioFunctions.end();)
				{
					if (!it->second.document || it->second.document->GetParentNode() == nullptr ||
						m_shell.find(it->second.window) == nullptr)
					{
						m_shell.close(it->second.window);
						it = m_audioFunctions.erase(it);
					}
					else
					{
						++it;
					}
				}
				updateMenus();
				// The panels' lights read the meters once a frame only while a panel is open.
				if (m_panelLights && instrumentPanels().empty())
					m_panelLights.reset();
				if (m_pluginWindowsHidden && instrumentPanels().empty() && m_openPluginEditors.empty())
					m_pluginWindowsHidden = false;
				if (const std::shared_ptr<ui::PoolPanel> pool = m_pool.lock())
					pool->update();
				// The cutting positions show while the quantize panel is open.
				if (m_eventDisplay && m_quantizePanel.expired())
					m_eventDisplay->setCuttingPositions({});
				updateMixerWindows();
				updateEditorOwner();
				updateEditorSuspension();
				if (m_keyboard && m_shell.find(m_keyboardWindow) == nullptr)
					m_keyboard.reset(); // so too: its notes end
				if (m_markers && m_shell.find(m_markersWindow) == nullptr)
					m_markers.reset(); // its project subscriptions and playback watch end with its window
				if (m_performanceMonitor && m_shell.find(m_performanceMonitorWindow) == nullptr)
					m_performanceMonitor.reset(); // it asks the engine only while its window is open
				if (m_mappingAssistant && m_shell.find(m_mappingAssistantWindow) == nullptr)
					m_mappingAssistant.reset(); // so too
				if (m_videoPlayer && m_shell.find(m_videoPlayerWindow) == nullptr)
				{
					m_videoPlayer.reset(); // its subscriptions and playback watch end with its window
					m_videoSettingsChanged.reset();
					m_videoPlayerSettings = engine::Json();
				}
				if (m_pannerPanel && m_shell.find(m_pannerWindow) == nullptr)
				{
					m_pannerPanel.reset(); // its subscriptions end with its window
					m_pannerWindow = 0;
				}
				// The project window selects events, markers, arranger, tempo or time signature events: an event
				// selected deselects the others.
				if (m_eventDisplay && m_markerLines && m_eventDisplay->selection() != m_eventSelection)
				{
					m_eventSelection = m_eventDisplay->selection();
					if (!m_eventSelection.empty())
					{
						m_markerLines->deselect();
						deselectTempoEvents();
						deselectLanes();
						if (m_signatureLane)
							m_signatureLane->row().setSelection({});
					}
				}
				// Track Selection Follows Event Selection (reference manual p. 1596): events just made wait for the
				// project that has them, unless tracks are selected meanwhile (onSelected).
				if (m_eventDisplay && m_eventDisplay->selectionsMade() != m_eventSelectionsMade)
				{
					m_eventSelectionsMade = m_eventDisplay->selectionsMade();
					m_followEvents = m_trackSelectionFollowsEvents;
				}
				if (m_followEvents && m_eventDisplay && m_trackList)
					if (const std::vector<uint64_t> tracks = m_eventDisplay->tracksOfSelection(); !tracks.empty())
						m_trackList->select(tracks);
				// So do automation points (#2011). Whatever selects markers or time signature events deselects the
				// points (onSelect, Sync Selection), so points selected beside them were selected later.
				if (m_eventDisplay && m_markerLines && m_eventDisplay->automationSelected())
				{
					m_markerLines->deselect();
					deselectTempoEvents();
					deselectLanes();
					if (m_signatureLane && !m_signatureLane->row().selection().empty())
						m_signatureLane->row().setSelection({});
				}
				// So does a range selected, e.g. between markers with the range tool: Delete deletes what was selected
				// last.
				if (m_eventDisplay && m_markerLines)
				{
					const std::optional<ui::RangeSelection>& range = m_eventDisplay->range();
					const bool same = range.has_value() == m_eventRange.has_value() &&
						(!range || !m_eventRange ||
							(range->start == m_eventRange->start && range->end == m_eventRange->end &&
								range->tracks == m_eventRange->tracks));
					if (!same)
					{
						m_eventRange = range;
						if (range)
						{
							m_markerLines->deselect();
							deselectTempoEvents();
							deselectLanes();
							if (m_signatureLane)
								m_signatureLane->row().setSelection({});
						}
					}
				}
				updateInfoLines();
				if (const std::shared_ptr<ui::ChordEditorPanel> editor = m_chordEditor.lock())
					editor->update();
				if (m_inPlace)
					m_inPlace->update();
				followSelection();
				follows = followExtensions() || follows;
				followQuantizeSelection();
				syncMixers();
				if (const std::shared_ptr<ui::InstrumentRack> rack = m_instrumentRack.lock())
					rack->selectionChanged(m_trackList ? m_trackList->selection() : std::vector<uint64_t>());
				tellMixdownSelection();
				// The inspector and the sampler panel show the first selected track.
				if (m_eventDisplay)
				{
					const std::vector<uint64_t> tracks =
						m_trackList ? m_trackList->selection() : std::vector<uint64_t>();
					const uint64_t first = tracks.empty() ? 0 : tracks.front();
					// The track quick controls' remote control drives the selected track (reference manual p. 1088),
					// and so do the generic remote's assignments to the selected channel (p. 1094).
					if (first != m_quickControlRemoteFocus)
					{
						m_quickControlRemoteFocus = first;
						const engine::Json focus = {
							{"track", first == 0 ? engine::Json(nullptr) : engine::Json(first)}};
						m_binding.send("quickControl.remoteFocus", focus);
						m_binding.send("genericRemote.focus", focus);
						m_binding.sendState("joystick.focus", focus);
					}
					// Enable Record on Selected MIDI and Audio Track (reference manual p. 1600).
					if (tracks != m_recordFocus)
					{
						m_recordFocus = tracks;
						m_binding.sendState("recording.followSelection", {{"tracks", tracks}});
					}
					if (const std::shared_ptr<ui::Inspector> inspector = m_inspector.lock())
						inspector->update(
							tracks, m_eventDisplay->project(), m_eventDisplay->loads(), m_eventDisplay->read());
					if (const std::shared_ptr<ui::SamplerPanel> sampler = m_sampler.lock())
						sampler->update(
							first, m_eventDisplay->project(), m_eventDisplay->loads(), m_eventDisplay->read());
					if (const std::shared_ptr<ui::DrumMachinePanel> drums = m_drums.lock())
						drums->update(
							first, m_eventDisplay->project(), m_eventDisplay->loads(), m_eventDisplay->read());
					if (m_pannerPanel)
						m_pannerPanel->update(m_eventDisplay->project(), m_eventDisplay->loads());
					updateModulators(first);
				}
				// Last, as the binding's update() lets the engine wake the UI for what arrives from then on.
				return m_lua.eventsLeft() || follows;
			});
		m_shell.onUnusedKey(
			[this](ui::Window& window, const ui::KeyPress& keys)
			{
				if (ui::OnScreenKeyboard* keyboard = this->keyboard();
					keyboard == nullptr || !keyboard->press(keys, m_keys.bound(window, keys)))
					m_keys.press(window, keys);
			});
		m_shell.onKeyReleased(
			[this](ui::Window&, const ui::KeyPress& keys)
			{
				if (ui::OnScreenKeyboard* keyboard = this->keyboard(); keyboard != nullptr)
					keyboard->release(keys);
				m_keys.released(keys);
				if (keys.focusLost)
				{
					// Also a button held, which the mouse button going up elsewhere doesn't end (#566).
					m_winding.stopAll();
					std::vector<ui::TransportControls*> controls{
						m_transportBar.get(), m_transportPanel.controls.get(), m_timeDisplay.controls.get()};
					if (const std::shared_ptr<ui::TransportControls> floating = m_floatingTransportBar.lock())
						controls.push_back(floating.get());
					for (ui::TransportControls* held : controls)
						if (held != nullptr)
							held->releaseHeld();
				}
			});
		// What a script's click or key changed shows in the menu before the script reads the DOM, as after a step.
		m_shell.onInputHandled([this] { updateMenus(); });
		m_shell.onDragOut([this](ui::Window& window) { return dragsToOtherWindow(window); });
		// Show Menu Bar in a window's title bar context menu (Windows, reference manual p. 55).
		m_shell.onMenuBarToggled(
			[this](ui::Window& window) { m_keys.run("window.menuBar", engine::Json::object(), window, nullptr); });
		// The on-screen keyboard's keys show what the new keyboard layout has at their places.
		m_shell.onKeymapChanged(
			[this]
			{
				if (ui::OnScreenKeyboard* keyboard = this->keyboard(); keyboard != nullptr)
					keyboard->relabel();
			});
	}

	void AppUi::setupTempoKeys()
	{
		m_keys.add({"window.markers", "Opens or closes the markers window.",
			// Later in the step: the key may be the markers window's own, which closing it would destroy.
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/) { m_shell.post([this] { toggleMarkers(); }); }});
		m_keys.bind({"Mod+M", "window.markers"});
		m_keys.add({"window.onScreenKeyboard", "Shows or hides the on-screen keyboard.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/) { m_shell.post([this] { toggleKeyboard(); }); }});
		m_keys.bind({"Alt+K", "window.onScreenKeyboard"});
		// The tempo track (reference manual pp. 1447, 1451).
		m_keys.add({"window.tempoTrack", "Opens or closes the tempo track editor.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/) { m_shell.post([this] { toggleTempoEditor(); }); }});
		m_keys.bind({"Mod+T", "window.tempoTrack"});
		m_keys.add({"window.arranger", "Opens or closes the arranger editor.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/) { m_shell.post([this] { toggleArranger(); }); }});
		m_keys.add({"window.admAuthoring", "Opens or closes the ADM authoring window.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/)
			{ m_shell.post([this] { toggleAdmAuthoring(); }); }});
		m_keys.add({"window.controlRoom", "Opens or closes the Control Room window.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/) { m_shell.post([this] { toggleControlRoom(); }); }});
		m_keys.add({"window.headTracking",
			"Opens or closes the Head Tracking window (reference manual pp. 862-863), which sets the tracking device, "
			"its OSC server's port and the orientation the Ambisonics decoder turns the sound field by.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/)
			{ m_shell.post([this] { toggleHeadTracking(); }); }});
		m_keys.add({"window.performanceMonitor",
			"Opens or closes the audio performance monitor (reference manual p. 1589), which shows the processing load "
			"over time with its dropouts, the measurement's numbers, the audio device's block size and latencies, and "
			"the load of each plug-in. audio.resetPerformance starts a new measurement.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/)
			{ m_shell.post([this] { togglePerformanceMonitor(); }); }});
		m_keys.add({"window.videoPlayer",
			"Opens or closes the video player window (reference manual p. 1533), which "
			"shows the frame of the video that plays at the project cursor, with its timecode. Decoding the pictures "
			"needs a codec library Kuhbeat doesn't have yet, so the window shows the frame's timecode (video.frameAt).",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/) { m_shell.post([this] { toggleVideoPlayer(); }); }});
		m_keys.bind({"F8", "window.videoPlayer"});
		// The video player window's size items run these UI commands, which send video.set and then resize the window
		// even when video.set changes nothing because the size is already set (reference manual p. 1533).
		for (const auto& [command, size, description] :
			{std::tuple{"video.playerSizeQuarter", "quarter",
				 "Sets the video player window to a quarter of the video's size."},
				std::tuple{"video.playerSizeHalf", "half", "Sets the video player window to half the video's size."},
				std::tuple{"video.playerSizeActual", "actual", "Sets the video player window to the video's own size."},
				std::tuple{
					"video.playerSizeDouble", "double", "Sets the video player window to twice the video's size."}})
		{
			m_keys.add(
				{command, description, [this, value = std::string(size)](ui::Window& /*window*/, Rml::Element* /*zone*/)
					{
						m_binding.send("video.set", {{"playerSize", value}},
							[this](const engine::Result& result)
							{
								if (result.ok())
									applyVideoPlayerSize();
							});
					}});
			m_keys.checkWhen(command,
				[this, value = std::string(size)](const engine::Json&)
				{
					return m_videoPlayerSettings.is_object() &&
						m_videoPlayerSettings.value("playerSize", std::string()) == value;
				});
		}
		m_keys.checkWhen("video.set",
			[this](const engine::Json& parameters)
			{
				if (!m_videoPlayerSettings.is_object() || parameters.empty())
					return false;
				const auto items = parameters.items();
				return std::all_of(items.begin(), items.end(),
					[this](const auto& item)
					{
						return m_videoPlayerSettings.contains(item.key()) &&
							m_videoPlayerSettings.at(item.key()) == item.value();
					});
			});
		// Tap Tempo's key (pp. 1455-1458): a tap on the transport bar's button.
		m_keys.add({"transport.tapTempo",
			"A tap of Tap Tempo: taps in time set the tempo as the Tap Tempo Mode says once they stop.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/)
			{
				if (m_transportBar)
					m_transportBar->tap();
			}});
		m_keys.bind({"Shift+Space", "transport.tapTempo"});
		m_keys.add({"tempo.toggleTrack", "Switches between fixed tempo and tempo track mode (Activate Tempo Track).",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/)
			{
				m_binding.send("project.get", engine::Json::object(),
					[this](const engine::Result& result)
					{
						if (result.ok())
							m_binding.send(
								"project.set", {{"tempoTrackActive", !result.value.value("tempoTrackActive", false)}});
					});
			}});
		// Insert Tempo Event at Cursor (reference manual pp. 1452-1453): a key command without a key, whose dialog
		// starts at the tempo at the cursor and adds the tempo typed there (tempo.add).
		m_keys.add({"tempo.insertAtCursor", "Asks for a tempo and adds a tempo event with it at the project cursor.",
			[this](ui::Window& window, Rml::Element* /*zone*/)
			{
				m_binding.send("project.get", engine::Json::object(),
					[this, id = window.id()](const engine::Result& project)
					{
						if (!project.ok())
							return;
						m_binding.send("transport.get", engine::Json::object(),
							[this, id, context = ui::projectTime(project.value)](const engine::Result& transport)
							{
								ui::Window* found = m_shell.find(id);
								if (found == nullptr || !transport.ok())
									return;
								const auto cursor = transport.value.at("position").get<int64_t>();
								openDialog(*found, "insert-tempo.rml",
									{{"bpm", ui::tempoText(ui::currentTempo(context, cursor))}});
							});
					});
			}});
		// Insert Time Signature Event (p. 1469): a key command without a key, whose dialog starts at the signature at
		// the cursor and adds the signature typed at the bar the cursor is in (signature.add).
		m_keys.add({"signature.insertAtCursor",
			"Asks for a time signature and adds a time signature event with it at the bar the project cursor is in.",
			[this](ui::Window& window, Rml::Element* /*zone*/)
			{
				m_binding.send("project.get", engine::Json::object(),
					[this, id = window.id()](const engine::Result& project)
					{
						if (!project.ok())
							return;
						m_binding.send("transport.get", engine::Json::object(),
							[this, id, context = ui::projectTime(project.value)](const engine::Result& transport)
							{
								ui::Window* found = m_shell.find(id);
								if (found == nullptr || !transport.ok())
									return;
								const double seconds = static_cast<double>(std::max<int64_t>(
														   transport.value.at("position").get<int64_t>(), 0)) /
									context.sampleRate;
								const time::TimeSignature signature =
									context.signatures.signatureAt(context.tempo.toTicks(seconds));
								openDialog(*found, "insert-signature.rml",
									{{"numerator", std::to_string(signature.numerator)},
										{"denominator", std::to_string(signature.denominator)}});
							});
					});
			}});
		// Select All Events in the tempo track's context menu (p. 1450): every tempo event on its lane.
		m_keys.add({"tempo.selectAll", "Selects every tempo event on the tempo track.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/)
			{
				if (m_tempoLane)
					m_tempoLane->curve().selectAll();
			}});
		m_keys.enableWhen("tempo.selectAll",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/)
			{
				if (!m_trackList || !m_tempoLane || m_tempoLane->curve().tempo().track == 0)
					return false;
				const std::vector<uint64_t> tracks = m_trackList->selection();
				return std::find(tracks.begin(), tracks.end(), m_tempoLane->curve().tempo().track) != tracks.end();
			});
	}

	void AppUi::setupPanels()
	{
		// The project window's panels (reference manual pp. 54, 73, 75-98), which their tickets fill: the inspector
		// (docs/features/inspector.md) shows the selected track, the Channel zone's will show its channel strip (#107).
		for (const ProjectPanel& panel : g_projectPanels)
		{
			ui::Panel added{panel.id, panel.title, "project", panel.zone, {}};
			if (added.id == "meter")
				addMediaRack(); // the right zone's first tab
			if (added.id == "inspector")
				added.create = [this](Rml::Element& element) { return createInspector(element); };
			// The lower zone's editor (reference manual pp. 1132-1156) and, on the Visibility tab's Editor page, its
			// visibility; the Track page has the track visibility (#166).
			else if (added.id == "editor" || added.id == "visibility")
				added.create = [this, editor = added.id == "editor"](Rml::Element& element)
				{
					Rml::Element& page = editor || !m_trackVisibility ? element : m_trackVisibility->showPanel(element);
					auto shown = std::make_shared<ui::MidiEditor>(m_binding, m_strings, m_projectReads, page, "lower",
						editor ? ui::EditorPart::Editor : ui::EditorPart::Visibility,
						// Open in Separate Window: an editor window that is open takes the parts and comes to the
						// front.
						[this] { m_shell.raise(m_editor.window); });
					shown->setSampleEditorOpener([this](uint64_t event) { openSampleEditor(event); });
					shown->setDrumMapSetup([this] { m_shell.post([this] { openDrumMaps(m_main); }); });
					shown->setPlaybackPosition([this] { return m_engine.playbackPosition(); });
					shown->setCommandRunner([this](const std::string& command, Rml::Element* zone)
						{ m_keys.run(command, engine::Json::object(), m_main, zone); });
					if (editor)
					{
						m_lowerEditor = shown;
						shown->setLinkCursors([this] { return m_linkCursors; }, [this] { toggleLinkCursors(); },
							[this] { lowerViewChanged(); }, [this] { followLinkedCursors(); });
					}
					return std::shared_ptr<void>(shown);
				};
			// The left zone's Editor tab: the lower zone editor's inspector sections, the key editor's Chord
			// Editing for now (reference manual pp. 77, 1200); Global Tracks isn't among them (p. 1144).
			else if (added.id == "lowerEditorInspector")
				added.create = [this](Rml::Element& element)
				{
					return std::make_shared<ui::MidiEditor>(
						m_binding, m_strings, m_projectReads, element, "lower", ui::EditorPart::EditorInspector);
				};
			// The meter display (reference manual pp. 533-538, docs/features/metering.md).
			else if (added.id == "meter")
				added.create = [this](Rml::Element& element)
				{ return std::make_shared<ui::MeterPanel>(m_meters, m_binding, m_strings, element); };
			else if (added.id == "automation")
				added.create = [this](Rml::Element& element) { return createAutomationPanel(element); };
			// The control room in the right zone (reference manual p. 520, docs/features/control-room.md).
			else if (added.id == "controlRoomPanel")
				added.create = [this](Rml::Element& element)
				{ return std::make_shared<ui::ControlRoomPanel>(m_binding, m_strings, element); };
			m_docking.add(std::move(added));
		}
		addInstruments();
		addMixers();
		addEditors();
		// The help panel (#1869, docs/features/context-help.md): what the element under the mouse does. Its tab starts
		// hidden: Window > Context Help shows it.
		m_docking.add({"help", "panel.help", "project", "left",
			[this](Rml::Element& element)
			{
				return std::make_shared<ui::HelpPanel>(m_contextHelp, m_strings, element,
					[this](const std::string& url)
					{
						if (m_openUrl)
							m_openUrl(url);
					});
			},
			true});
		// The edit history (reference manual pp. 110-111), a dialog there, which Edit > History opens.
		m_docking.add({"history", "panel.history", "project", "right", [this](Rml::Element& element)
			{ return std::make_shared<ui::HistoryPanel>(m_binding, m_strings, element); }});
		addStrips();
		addQuantize();
		addMidiFunctions();
		addExchangeFiles();
		addPool();
		// The chord pads (reference manual pp. 1346-1391, docs/features/chord-pads.md) in the lower zone.
		m_docking.add({"chordPads", "panel.chordPads", "project", "lower", [this](Rml::Element& element)
			{
				return std::make_shared<ui::ChordPadsPanel>(
					m_binding, m_strings, element,
					[this](float x, float y)
					{
						return m_eventDisplay ? m_eventDisplay->trackAt(x, y)
											  : std::optional<std::pair<uint64_t, int64_t>>();
					},
					[this] { return m_eventDisplay ? m_eventDisplay->selection() : std::vector<uint64_t>(); },
					[this](std::function<void(const std::string&)> import)
					{
						// Import from MIDI Loop (p. 1379): the loop chosen in the window the pads show in.
						const ui::Window* window = m_docking.windowOf("chordPads");
						ui::FileDialog dialog;
						dialog.title = m_strings.text("fileDialog.importFromMidiLoop");
						dialog.filters = {fileFilter("fileDialog.midiFiles", "mid;midi;smf"), allFilesFilter()};
						dialog.parent = (window != nullptr ? *window : m_main).id();
						m_shell.showFileDialog(dialog,
							[import = std::move(import)](const ui::FileDialogResult& result)
							{
								if (!result.error.empty())
									logging::warning("The file dialog failed: {}", result.error);
								if (!result.files.empty())
									import(result.files.front().u8string());
							});
					});
			}});
		// The chord track's chord editor and assistant (reference manual pp. 1321-1329, docs/features/chord-track.md).
		// Its tab starts hidden: Project > Chord Track > Show/Hide Chord Editor shows it.
		m_docking.add({"chordEditor", "panel.chordEditor", "project", "lower",
			[this](Rml::Element& element)
			{
				auto editor = std::make_shared<ui::ChordEditorPanel>(
					m_binding, m_strings, element, [this] { return m_chordLane.get(); });
				m_chordEditor = editor;
				return editor;
			},
			true});
		// The editor of the selected event's extension (reference manual pp. 707-708, docs/features/extensions.md).
		m_docking.add({"extension", "panel.extension", "project", "lower",
			[this](Rml::Element& element) { return createExtensionPanel(element); }, true});
		// The sampler panel (reference manual pp. 710-730, docs/features/sampler-track.md) in the lower zone, for the
		// selected sampler track. Import Audio File asks for the file in the window it shows in.
		m_docking.add({"sampler", "panel.sampler", "project", "lower", [this](Rml::Element& element)
			{
				auto sampler = std::make_shared<ui::SamplerPanel>(m_binding, m_strings, element,
					[this](uint64_t track, bool keepSettings)
					{
						const ui::Window* window = m_docking.windowOf("sampler");
						ui::FileDialog dialog;
						dialog.title = m_strings.text("fileDialog.importAudioFile");
						dialog.filters = {fileFilter("fileDialog.audioFiles",
											  "wav;w64;rf64;bwf;aif;aiff;aifc;flac;ogg;mp3;m4a;aac;mp4"),
							allFilesFilter()};
						dialog.parent = (window != nullptr ? *window : m_main).id();
						chooseProjectFile(dialog,
							[this, track, keepSettings](const std::filesystem::path& file)
							{
								// The panel shows why the file didn't load; without it, the file loads all the same.
								const std::string path = file.u8string();
								if (const std::shared_ptr<ui::SamplerPanel> panel = m_sampler.lock())
									panel->load(track, path, keepSettings);
								else
									m_binding.send("sampler.load",
										{{"track", track}, {"path", path}, {"keepSettings", keepSettings}});
							});
					});
				sampler->onPhraseDrop([this](uint64_t track, float x, float y) { dropSamplerPhrase(track, x, y); });
				m_sampler = sampler;
				return sampler;
			}});
		// The drum machine (reference manual pp. 938-977, docs/features/drum-track.md) in the lower zone, for the
		// selected drum track. Load asks for the file in the window it shows in, Add Drum Track opens the add track
		// dialog there.
		m_docking.add({"drumMachine", "panel.drumMachine", "project", "lower", [this](Rml::Element& element)
			{
				auto drums = std::make_shared<ui::DrumMachinePanel>(
					m_binding, m_strings, element,
					[this](uint64_t track, int pad)
					{
						const ui::Window* window = m_docking.windowOf("drumMachine");
						ui::FileDialog dialog;
						dialog.title = m_strings.text("fileDialog.loadSample");
						dialog.filters = {fileFilter("fileDialog.audioFiles",
											  "wav;w64;rf64;bwf;aif;aiff;aifc;flac;ogg;mp3;m4a;aac;mp4"),
							allFilesFilter()};
						dialog.parent = (window != nullptr ? *window : m_main).id();
						chooseProjectFile(dialog,
							[this, track, pad](const std::filesystem::path& file)
							{
								const std::string path = file.u8string();
								if (const std::shared_ptr<ui::DrumMachinePanel> panel = m_drums.lock())
									panel->load(track, pad, path);
								else
									m_binding.send("drum.loadPad", {{"track", track}, {"pad", pad}, {"path", path}});
							});
					},
					[this]
					{
						ui::Window* window = m_docking.windowOf("drumMachine");
						m_keys.run("project.addDrumTrack", engine::Json::object(), window != nullptr ? *window : m_main,
							nullptr);
					},
					[this](uint64_t track, const std::string& mode)
					{
						// The track preset dialog for the drum track shown, as the track list's Load and Save Track
						// Preset open it for the selected tracks.
						ui::Window* window = m_docking.windowOf("drumMachine");
						openDialog(window != nullptr ? *window : m_main, "track-preset.rml",
							{{"mode", mode}, {"tracks", std::to_string(track)}});
					});
				m_drums = drums;
				return drums;
			}});
		// The Modulators tab (reference manual pp. 1064-1073, docs/features/modulators.md) in the lower zone, for the
		// selected track, unless Keep track pins one.
		m_docking.add({"modulators", "panel.modulators", "project", "lower", [this](Rml::Element& element)
			{
				auto modulators = std::make_shared<ui::ModulatorsPanel>(m_binding, m_strings, m_meters, element,
					modulatorActions(), element.GetContext() != &m_main.context());
				m_modulators = modulators;
				return modulators;
			}});
		// The MIDI Remote tab (reference manual pp. 1014-1032, docs/features/controller-surfaces.md) in the lower zone.
		m_docking.add({"midiRemote", "panel.midiRemote", "project", "lower", [this](Rml::Element& element)
			{
				auto panel = std::make_shared<ui::MidiRemotePanel>(
					m_binding, m_projectReads, m_strings, element, m_keys,
					[this](const std::string& folder)
					{
						if (m_openExternally && !folder.empty())
							m_openExternally(std::filesystem::u8path(folder), false);
					},
					[this] { m_shell.post([this] { m_docking.setFloating("midiRemote", true); }); },
					[this] { openOnce(m_main, "add-midi-controller-surface.rml", m_addMidiSurface); },
					[this](const std::string& surface, const std::string& control)
					{ m_shell.post([this, surface, control] { openMappingAssistant(surface, control); }); });
				m_midiRemotePanel = panel;
				return panel;
			}});
		m_docking.addKeyCommands(m_keys);
		// What the pool's commands did, sent from its toolbar or the Media menu, shows in the pool, which opens for
		// it: its window comes to the front if it is in one of its own.
		for (const char* command :
			{"pool.removeUnused", "media.removeMissing", "media.conform", "media.prepareArchive"})
			m_poolResults.push_back(m_binding.onResult(
				command, [this, command](const engine::Result& result) { reportInPool(command, result); }));

		m_keys.add({"window.chordPads", "Shows or hides the chord pads in the lower zone.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/)
			{
				if (m_docking.showing("chordPads") && m_docking.windowOf("chordPads") == nullptr)
					m_docking.setVisible("project", "lower", false);
				else
					m_docking.open("chordPads");
			}});
		m_keys.bind({"Mod+Shift+C", "window.chordPads"});
		m_keys.add({"window.musicalScales",
			"Opens the Musical Scale Setup, which adds, changes and removes the user's own musical scales and chooses "
			"the scales that the lists offer. It plays scales on the selected MIDI or instrument track.",
			[this](ui::Window& window, Rml::Element* /*zone*/)
			{
				std::string tracks;
				for (const uint64_t track : m_trackList ? m_trackList->selection() : std::vector<uint64_t>())
					tracks += (tracks.empty() ? "" : ",") + std::to_string(track);
				openDialog(window, "musical-scales.rml", {{"tracks", tracks}});
			}});
		m_keys.add({"window.chordEditor",
			"Shows or hides the chord editor with the Chord Assistant, for the selected chord event, in the lower "
			"zone.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/)
			{
				if (m_docking.showing("chordEditor") && m_docking.windowOf("chordEditor") == nullptr)
					m_docking.setVisible("project", "lower", false);
				else
					m_docking.open("chordEditor");
			}});
		addSamplerKeys();
		m_keys.add({"window.drumMachine", "Shows the drum machine, which edits the selected drum track.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/) { m_docking.open("drumMachine"); }});
		// Open Modulators in Lower Zone and Open Modulators in Window (reference manual p. 1049).
		m_keys.add({"window.modulators", "Shows or hides the modulators in the lower zone.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/)
			{
				if (m_docking.showing("modulators") && m_docking.windowOf("modulators") == nullptr)
					m_docking.setVisible("project", "lower", false);
				else
					m_docking.open("modulators");
			}});
		m_keys.add({"window.modulatorsWindow", "Opens the modulators in a window of their own.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/) { m_docking.setFloating("modulators", true); }});
		// Context help shows or hides its panel, in the left zone or its own window; the user's layout keeps which.
		m_keys.add({"window.help", "Shows or hides the help panel, which tells what the element under the mouse does.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/)
			{
				if (m_docking.showing("help"))
				{
					m_docking.setFloating("help", false);
					m_docking.setTabHidden("help", true);
				}
				else
				{
					m_docking.setTabHidden("help", false);
					m_docking.open("help");
				}
			}});
		m_keys.add({"window.history", "Shows the edit history, where steps are undone and redone.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/) { m_docking.open("history"); }});
		// The automation panel (reference manual pp. 882-894, docs/features/automation-panel.md): Project > Automation
		// or F6 opens it in the right zone, or brings its window to the front.
		m_keys.add({"window.automation", "Shows the automation panel.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/) { m_docking.open("automation"); }});
		m_keys.bind({"F6", "window.automation"});
		m_keys.add({"window.controlRoomPanel",
			"Shows the control room in the project window's right zone: its channels' switches, sources and levels, "
			"and the speakers of the main mix.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/) { m_docking.open("controlRoomPanel"); }});
		m_keys.add({"window.pool", "Shows the pool, the project's clips and media files.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/) { m_docking.open("pool"); }});
		m_keys.bind({"Mod+P", "window.pool"});
		m_keys.add({"pool.import", "Imports audio files into the pool, without events.",
			[this](ui::Window& window, Rml::Element* /*zone*/)
			{
				chooseImport(window, m_strings.text("fileDialog.importMedium"),
					{fileFilter("fileDialog.audioFiles",
						 "wav;w64;rf64;bwf;aif;aiff;aifc;flac;ogg;mp3;m4a;aac;mp4;rx2;rex;rcy"),
						allFilesFilter()},
					true, true);
			}});
		const auto insertPoolClips = [this](bool oneTrack)
		{
			const std::shared_ptr<ui::PoolPanel> pool = m_pool.lock();
			if (!pool)
				return;
			const std::vector<uint64_t> clips = pool->selectedClips();
			if (clips.empty())
				return;
			uint64_t track = 0;
			if (m_trackList && m_eventDisplay && !m_trackList->selection().empty())
			{
				// The first audio track of the selection; a new track only when it has none (#2721).
				for (const uint64_t selected : m_trackList->selection())
				{
					for (const engine::Json& item : m_eventDisplay->project().value("tracks", engine::Json::array()))
						if (item.at("id") == selected && item.at("type") == "audio")
							track = selected;
					if (track != 0)
						break;
				}
			}
			engine::Json parameters = {{"clips", clips}, {"oneTrack", oneTrack}};
			if (track != 0)
				parameters["track"] = track;
			m_binding.send("pool.insert", parameters);
		};
		m_keys.add({"pool.insertOneTrack", "Inserts the selected pool clips into the project on one track.",
			[insertPoolClips](ui::Window&, Rml::Element*) { insertPoolClips(true); }});
		m_keys.add(
			{"pool.insertSeparateTracks", "Inserts each selected pool clip into the project on a track of its own.",
				[insertPoolClips](ui::Window&, Rml::Element*) { insertPoolClips(false); }});
		const auto hasPoolSelection = [this](ui::Window&, Rml::Element*)
		{
			const std::shared_ptr<ui::PoolPanel> pool = m_pool.lock();
			return pool != nullptr && !pool->selectedClips().empty();
		};
		m_keys.enableWhen("pool.insertOneTrack", hasPoolSelection);
		m_keys.enableWhen("pool.insertSeparateTracks", hasPoolSelection);
		m_keys.add({"pool.findMissing", "Opens the Resolve Missing Files dialog, which finds the missing media files.",
			[this](ui::Window& window, Rml::Element* /*zone*/) { openMissingFiles(window); }});
		m_lua.addFunction("ui.chooseMissingPath",
			[this](const engine::Json& parameters)
			{
				chooseMissingPath(parameters.value("media", uint64_t{0}), parameters.value("name", std::string()));
				return engine::Json::object();
			});
		m_keys.add({"pool.prepareArchive",
			"Copies the media from outside the project folder into it, after asking in the pool, which opens for it.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/)
			{
				m_docking.open("pool");
				if (const std::shared_ptr<ui::PoolPanel> pool = m_pool.lock())
					pool->prepareArchive();
			}});
		m_keys.add({"pool.cleanup",
			"Removes the files of the media folders that nothing uses from the disk, after asking in the pool, which "
			"opens for it.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/)
			{
				m_docking.open("pool");
				if (const std::shared_ptr<ui::PoolPanel> pool = m_pool.lock())
					pool->cleanup();
			}});
		addPoolCommands();
	}

	void AppUi::addPoolCommands()
	{
		m_keys.add({"pool.removeUnusedMedia",
			"Removes the clips that nothing uses from the pool or moves them to its Trash, after asking in the pool, "
			"which opens for it.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/)
			{
				m_docking.open("pool");
				if (const std::shared_ptr<ui::PoolPanel> pool = m_pool.lock())
					pool->removeUnused();
			}});
		m_keys.add({"pool.emptyTrash",
			"Deletes the files of the clips in the pool's Trash from the disk, after asking in the pool, which opens "
			"for it.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/)
			{
				m_docking.open("pool");
				if (const std::shared_ptr<ui::PoolPanel> pool = m_pool.lock())
					pool->emptyTrash();
			}});
		m_keys.add({"pool.selectInProject", "Selects the events that play the pool's selected clips.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/)
			{
				const std::shared_ptr<ui::PoolPanel> pool = m_pool.lock();
				if (!pool || !m_eventDisplay)
					return;
				// An event inside an audio part can't be selected in the project window: its part is.
				std::vector<uint64_t> events;
				for (const engine::Json* event : m_eventDisplay->eventsPlaying(pool->selectedClips()))
				{
					const auto part = event->value("part", uint64_t{0});
					events.push_back(part != 0 ? part : event->at("id").get<uint64_t>());
				}
				if (events.empty())
					pool->showMessage(m_strings.text("pool.notInProject"), false);
				else
					m_eventDisplay->select(std::move(events));
			}});
		m_keys.enableWhen("pool.selectInProject",
			[this](ui::Window&, Rml::Element*)
			{
				const std::shared_ptr<ui::PoolPanel> pool = m_pool.lock();
				return pool != nullptr && !pool->selectedClips().empty();
			});
		m_keys.add({"audio.findSelectedInPool", "Shows the clips of the selected audio events in the pool.",
			[this](ui::Window& /*window*/, Rml::Element* zone)
			{
				std::vector<uint64_t> clips = clipsOfSelection(zone);
				if (clips.empty())
					return;
				m_docking.open("pool");
				if (const std::shared_ptr<ui::PoolPanel> pool = m_pool.lock())
					pool->reveal(std::move(clips));
			}});
		m_keys.enableWhen("audio.findSelectedInPool",
			[this](ui::Window&, Rml::Element* zone) { return !clipsOfSelection(zone).empty(); });
	}

	std::vector<uint64_t> AppUi::clipsOfSelection(Rml::Element* zone)
	{
		std::vector<uint64_t> clips;
		if (!m_eventDisplay || !m_eventDisplay->project().is_object())
			return clips;
		const ui::AudioPartEditor* editor = audioPartEditorOf(zone);
		const std::vector<uint64_t>& selection = editor != nullptr ? editor->selection() : m_eventDisplay->selection();
		if (selection.empty())
			return clips; // the main menu asks in every frame
		const std::set<uint64_t> selected(selection.begin(), selection.end());
		std::set<uint64_t> found;
		for (const engine::Json& event : m_eventDisplay->project().at("audioEvents"))
			if (selected.count(event.at("id").get<uint64_t>()) != 0 ||
				(editor == nullptr && selected.count(event.value("part", uint64_t{0})) != 0))
				found.insert(event.at("clip").get<uint64_t>());
		clips.assign(found.begin(), found.end());
		return clips;
	}

	void AppUi::setupFileCommands()
	{
		addAudioConnections();
		m_keys.add({"window.studioSetup", "Opens the settings window on the studio setup: the audio and MIDI devices.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/) { openSettings("studioSetup"); }});
		// Studio > Plug-in Manager (#117, docs/features/plugin-manager.md, reference manual pp. 999-1006).
		m_keys.add({"window.pluginManager",
			"Opens the plug-in manager, which lists the known plugins, hides them, reactivates blocklisted ones and "
			"edits the plug-in collections.",
			[this](ui::Window& window, Rml::Element* /*zone*/)
			{ openOnce(window, "plugin-manager.rml", m_pluginManager); }});
		m_keys.add({"window.mappingAssistant",
			"Opens the MIDI Remote Mapping Assistant, which maps the controls of a MIDI controller to functions.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/)
			{ m_shell.post([this] { openMappingAssistant(); }); }});
		m_lua.addFunction("ui.midiRemoteAddSurface",
			[this](const engine::Json&)
			{
				openOnce(callingWindow(), "add-midi-controller-surface.rml", m_addMidiSurface);
				return engine::Json::object();
			});
		m_lua.addFunction("ui.midiRemoteEditSurface",
			[this](const engine::Json& parameters)
			{
				const auto surface = parameters.find("surface");
				if (!parameters.is_object() || surface == parameters.end() || !surface->is_string())
					throw std::invalid_argument("ui.midiRemoteEditSurface needs a table with a surface");
				const std::string id = surface->get<std::string>();
				m_shell.post([this, id] { showMidiRemoteEditor(id); });
				return engine::Json::object();
			});
		m_lua.addFunction("ui.midiRemoteImportScript",
			[this](const engine::Json&)
			{
				importMidiRemoteScript();
				return engine::Json::object();
			});
		m_keys.add({"pluginManager.report",
			"Saves the plug-in report, a text about the system and the known plugins, into a file that the user "
			"chooses.",
			[this](ui::Window& window, Rml::Element* /*zone*/)
			{
				exportFile(window, m_strings.text("pluginManager.report"), fileFilter("fileDialog.textFiles", "txt"),
					"Plug-in Report.txt", "plugins.report", "notices.exportPluginReport");
			}});
		m_keys.add({"window.systemComponents",
			"Opens the System Component Information, which lists the MIDI effects, audio codecs and project formats "
			"that "
			"GNUbase has, and activates MIDI effects.",
			[this](ui::Window& window, Rml::Element* /*zone*/)
			{ openOnce(window, "system-components.rml", m_systemComponents); }});
		m_keys.add({"systemComponents.export",
			"Exports the system component information into an XML file that the user chooses.",
			[this](ui::Window& window, Rml::Element* /*zone*/)
			{
				exportFile(window, m_strings.text("systemComponents.title"), fileFilter("fileDialog.xmlFiles", "xml"),
					"System Components.xml", "system.exportComponents", "notices.exportSystemComponents");
			}});
		m_keys.add({"window.midiDeviceManager",
			"Opens the MIDI device manager, which installs and removes MIDI devices and shows their patch banks.",
			[this](ui::Window& window, Rml::Element* /*zone*/)
			{ openOnce(window, "midi-devices.rml", m_midiDevices); }});
		m_keys.add({"window.projectSetup",
			"Opens the settings window on the project setup: the project's sample rate, record format, frame rate, "
			"start "
			"time, length, time display, pan law and maximum volume.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/) { openSettings("projectSetup"); }});
		m_keys.bind({"Shift+S", "window.projectSetup"});
		addMetronomeSetup();
		// For the project setup dialog: a timecode at a project frame rate (see project.set), and the seconds of one
		// typed (none for text that isn't one).
		m_lua.addFunction("ui.formatTimecode",
			[](const engine::Json& parameters)
			{
				const time::FrameRate rate =
					time::frameRateFromName(parameters.value("frameRate", "25")).value_or(time::g_fps25);
				const double seconds = parameters.at("seconds").get<double>();
				return engine::Json{{"text", time::formatTimecode(time::toTimecode(seconds, rate), rate)}};
			});
		m_lua.addFunction("ui.parseTimecode",
			[](const engine::Json& parameters)
			{
				ui::TimeContext context;
				context.frameRate =
					time::frameRateFromName(parameters.value("frameRate", "25")).value_or(time::g_fps25);
				const std::optional<double> seconds =
					ui::parseTime(ui::TimeFormat::Timecode, parameters.at("text").get<std::string>(), context);
				return seconds ? engine::Json{{"seconds", *seconds}} : engine::Json::object();
			});
		// For panels that measure how long a button was held, like the control room's Talk: seconds since the UI
		// started, with fractions, where os.time counts whole seconds only.
		m_lua.addFunction("ui.elapsedTime",
			[](const engine::Json&)
			{
				auto* system = Rml::GetSystemInterface();
				return engine::Json(system != nullptr ? system->GetElapsedTime() : 0.0);
			});
		m_keys.add({"window.preferences",
			"Opens the settings window on the user's preferences, page by page, with their presets.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/) { openSettings("preferences"); }});
		// For the preferences dialog: the themes there are, each with the name the UI shows for it, and the tool
		// modifiers that ui.toolModifiers overrides.
		m_lua.addFunction("ui.themes",
			[this](const engine::Json&)
			{
				engine::Json themes = engine::Json::array();
				for (const ui::Theme& theme : m_themes.themes())
					themes.push_back({{"id", theme.id}, {"name", theme.name}});
				return engine::Json{{"themes", std::move(themes)}};
			});
		// For the track controls settings dialog's preview: a track control as the track list draws it.
		m_lua.addFunction("ui.trackControlRml", [this](const engine::Json& parameters)
			{ return engine::Json(ui::trackControlRml(m_strings, parameters.at("control").get<std::string>())); });
		// For the Metering - Appearance preferences' Scale list and its meter: the Peak Program Meter scales with
		// their range at the alignment level, as the meters draw them (ui/meterpanel.h).
		m_lua.addFunction("ui.meterScales",
			[](const engine::Json& parameters)
			{
				engine::Json scales = engine::Json::array();
				for (const auto& [id, name] : ui::meterScaleNames())
				{
					const ui::MeterScale scale = ui::meterScale(id, parameters.value("alignment", -18.0F));
					scales.push_back({{"id", id}, {"name", name}, {"min", scale.min}, {"max", scale.max}});
				}
				return engine::Json{{"scales", std::move(scales)}};
			});
		m_lua.addFunction("ui.toolModifierDefaults",
			[](const engine::Json&) { return engine::Json{{"modifiers", ui::EventDisplay::defaultToolModifiers()}}; });
		// For the add track dialog's Time Offset: a position typed in a time format, as position displays show it in
		// the project (ui/timeformat.h), in seconds and ticks; nothing for text that isn't one. The project window's
		// event display has the project's time, so this doesn't wait for the engine (#814).
		m_lua.addFunction("ui.parseTime",
			[this](const engine::Json& parameters)
			{
				const std::optional<ui::TimeFormat> format =
					ui::timeFormatFromName(parameters.value("format", std::string()));
				if (!format || !m_eventDisplay || m_eventDisplay->project().is_null())
					return engine::Json::object();
				const ui::TimeContext& context = m_eventDisplay->time();
				const std::optional<double> seconds =
					ui::parseTime(*format, parameters.at("text").get<std::string>(), context);
				return seconds ? engine::Json{{"seconds", *seconds}, {"ticks", context.tempo.toTicks(*seconds)}}
							   : engine::Json::object();
			});
		// For the Export Audio Mixdown dialog's range: a position in samples as position displays show it in a
		// project's primary time format, and the samples of one typed (none for text that isn't one). project has what
		// converts it, as project.get returns it, and userFramesPerSecond.
		const auto projectContext = [](const engine::Json& parameters)
		{
			const engine::Json& project = parameters.at("project");
			return std::pair{ui::projectTime(project, project.value("userFramesPerSecond", 30)),
				ui::timeFormatFromName(project.at("timeFormat").get<std::string>())
					.value_or(ui::TimeFormat::BarsBeats)};
		};
		m_lua.addFunction("ui.formatPosition",
			[projectContext](const engine::Json& parameters)
			{
				const auto [context, format] = projectContext(parameters);
				const double seconds = parameters.at("samples").get<double>() / context.sampleRate;
				return engine::Json{{"text", ui::formatTime(format, seconds, context)}};
			});
		m_lua.addFunction("ui.parsePosition",
			[projectContext](const engine::Json& parameters)
			{
				const auto [context, format] = projectContext(parameters);
				const std::optional<double> seconds =
					ui::parseTime(format, parameters.at("text").get<std::string>(), context);
				return seconds ? engine::Json{{"samples", ui::positionSamples(*seconds, context.sampleRate)}}
							   : engine::Json::object();
			});
		// File > Import (docs/features/file-import.md): the OS's file dialog, then the event display imports the files.
		m_keys.add({"file.importAudio", "Imports audio files into the project window at the project cursor.",
			[this](ui::Window& window, Rml::Element* /*zone*/)
			{
				chooseImport(window, m_strings.text("fileDialog.importAudioFiles"),
					{fileFilter("fileDialog.audioFiles",
						 "wav;w64;rf64;bwf;aif;aiff;aifc;flac;ogg;mp3;m4a;aac;mp4;rx2;rex;rcy"),
						allFilesFilter()},
					true, false);
			}});
		// File > Import > Audio from Video File, and Media > Extract Audio from Video File into the pool only
		// (reference manual pp. 363, 1541, #479).
		for (const bool clipsOnly : {false, true})
			m_keys.add({clipsOnly ? "pool.extractAudio" : "file.importVideoAudio",
				clipsOnly ? "Extracts the audio of video files into the pool, without events."
						  : "Imports the audio of video files into the project window at the project cursor.",
				[this, clipsOnly](ui::Window& window, Rml::Element* /*zone*/)
				{
					chooseImport(window, m_strings.text("fileDialog.importAudioFromVideoFile"),
						{fileFilter("fileDialog.videoFiles", "mp4;m4v;mov;avi"), allFilesFilter()}, true, clipsOnly);
				}});
		m_keys.add({"file.importAudioCd", "Opens the Import from Audio CD dialog, which imports tracks of an audio CD.",
			[this](ui::Window& window, Rml::Element* /*zone*/) { openDialog(window, "import-audio-cd.rml"); }});
		// File > Import > MIDI File asks first whether to create a new project (reference manual p. 365, #478).
		m_keys.add({"file.importMidi",
			"Imports a standard MIDI file, into a new project or the open one, as the user chooses, with the options "
			"of the user settings midi.import*.",
			[this](ui::Window& window, Rml::Element* /*zone*/) { openDialog(window, "import-midi.rml"); }});
		m_lua.addFunction("ui.importMidi",
			[this](const engine::Json& parameters)
			{
				chooseMidiImport(callingWindow(), parameters.value("newProject", false));
				return engine::Json::object();
			});
		// File > Export > MIDI File (reference manual pp. 207-208, #2765): the file chosen in the OS's save dialog,
		// then the MIDI Export Options dialog, which runs this with its options and sends midiFile.export.
		m_keys.add({"file.exportMidi", "Exports MIDI and instrument tracks as a standard MIDI file.",
			[this](ui::Window& window, Rml::Element* /*zone*/)
			{
				ui::FileDialog dialog;
				dialog.kind = ui::FileDialogKind::Save;
				dialog.title = m_strings.text("fileDialog.exportMidiFile");
				dialog.filters = {fileFilter("fileDialog.midiFiles", "mid;midi;smf"), allFilesFilter()};
				dialog.location = "Export.mid";
				dialog.parent = window.id();
				m_shell.showFileDialog(dialog,
					[this, id = window.id()](const ui::FileDialogResult& chosen)
					{
						if (!chosen.error.empty())
							logging::warning("The file dialog failed: {}", chosen.error);
						if (chosen.files.empty())
							return;
						ui::Window* found = m_shell.find(id);
						if (found == nullptr)
							return;
						std::filesystem::path file = chosen.files.front();
						if (file.extension().empty())
							file += ".mid";
						openDialog(*found, "midi-export-options.rml", {{"path", file.u8string()}});
					});
			}});
		m_lua.addFunction("ui.midiExport",
			[this](const engine::Json& parameters)
			{
				if (m_eventDisplay == nullptr)
					return engine::Json::object();
				engine::Json command = {{"path", parameters.at("path")},
					{"type", parameters.value("type0", false) ? 0 : 1},
					{"ppq", static_cast<int>(parameters.at("resolution").get<double>())},
					{"markers", parameters.value("markers", true)},
					{"inspectorPatch", parameters.value("inspectorPatch", false)},
					{"inspectorVolumePan", parameters.value("inspectorVolumePan", false)},
					{"automation", parameters.value("automation", false)},
					{"inserts", parameters.value("inserts", false)}, {"sends", parameters.value("sends", false)},
					{"delay", parameters.value("delay", false)}};
				if (parameters.value("locatorRange", false))
				{
					const auto left = static_cast<int64_t>(parameters.at("left").get<double>());
					const auto right = static_cast<int64_t>(parameters.at("right").get<double>());
					const ui::TimeContext& time = m_eventDisplay->time();
					command["range"] = {{"start", time.tempo.toTicks(left, time.sampleRate)},
						{"end", time.tempo.toTicks(right, time.sampleRate)}};
				}
				const ui::WindowId window = callingWindow().id();
				m_binding.send("midiFile.export", std::move(command),
					[this, window](const engine::Result& result)
					{
						if (!result.ok())
							m_files.showError(window, result.error);
					});
				return engine::Json::object();
			});
		for (const char* command : {"file.importAudio", "file.importAudioCd", "file.importVideoAudio",
				 "file.importMidi", "file.exportMidi", "pool.import", "pool.extractAudio"})
			m_keys.enableWhen(command, [this](ui::Window&, Rml::Element*) { return m_eventDisplay != nullptr; });
		// File > Export (docs/features/mixdown.md): the Export Audio Mixdown dialog, and Quick Audio Export into a WAV
		// file chosen in the OS's file dialog.
		m_keys.add({"file.exportMixdown", "Opens the Export Audio Mixdown dialog.",
			[this](ui::Window& window, Rml::Element* /*zone*/) { openDialog(window, "export-mixdown.rml"); }});
		m_keys.add({"file.exportVideo", "Opens the Export Video dialog, which replaces the audio in video files.",
			[this](ui::Window& window, Rml::Element* /*zone*/) { openDialog(window, "export-video.rml"); }});
		m_keys.enableWhen("file.exportVideo", [this](ui::Window&, Rml::Element*) { return m_eventDisplay != nullptr; });
		m_keys.add({"file.quickExport", "Exports the main mix of the whole project into a WAV file.",
			[this](ui::Window& window, Rml::Element* /*zone*/)
			{
				ui::FileDialog dialog;
				dialog.kind = ui::FileDialogKind::Save;
				dialog.title = m_strings.text("fileDialog.quickAudioExport");
				dialog.filters = {fileFilter("fileDialog.waveFiles", "wav")};
				dialog.location = "Mixdown.wav";
				dialog.parent = window.id();
				m_shell.showFileDialog(dialog,
					[this, id = window.id()](const ui::FileDialogResult& chosen)
					{
						if (!chosen.error.empty())
							logging::warning("The file dialog failed: {}", chosen.error);
						if (chosen.files.empty())
							return;
						std::filesystem::path file = chosen.files.front();
						if (file.extension().empty())
							file += ".wav";
						// A job: m_files shows its progress and why it failed, as for mixdown.export, and
						// quickExportEnded opens the file's folder once it is done.
						m_binding.send("mixdown.quickExport", {{"path", file.u8string()}},
							[this, id](const engine::Result& result)
							{
								if (!result.ok())
								{
									m_files.showError(id, result.error);
									return;
								}
								const auto job = result.value.at("job").at("id").get<uint64_t>();
								m_quickExports.insert(job);
								// The job may have ended before its command's result came: job.get tells.
								m_binding.send("job.get", {{"job", job}},
									[this](const engine::Result& state)
									{
										if (state.ok())
											quickExportEnded(state.value.at("job"));
									});
							});
					});
			}});
		m_quickExportEnded.push_back(m_binding.on(
			"job.finished", [this](const engine::Event& event) { quickExportEnded(event.data.at("job")); }));
		// File > Export and File > Import > Tempo Track (docs/features/tempo-track.md) and Markers
		// (docs/features/markers.md): their files, chosen in the OS's file dialog.
		struct TrackFile
		{
			const char* name;      // in the exported file's name
			const char* command;   // the UI commands' suffix
			const char* engine;    // the engine commands' prefix
			const char* filter;    // the string table's id for the files that the dialog shows
			const char* type;      // ... and for what they hold, which the dialog's title names
			const char* extension; // an exported file without one gets it
			const char* exportDescription;
			const char* importDescription;
		};
		for (const TrackFile& kind :
			{TrackFile{"Tempo Track", "Tempo", "tempo", "fileDialog.tempoTrackFiles", "fileDialog.tempoTrack", "xml",
				 "Exports the tempo track and the time signature events into an XML file.",
				 "Replaces the tempo track and the time signature events with those of an "
				 "exported file."},
				TrackFile{"Markers", "Markers", "marker", "fileDialog.markerFiles", "fileDialog.markers", "csv",
					"Exports the marker tracks into a CSV file.",
					"Adds the marker tracks of a CSV file to the project."}})
		{
			for (const bool exporting : {true, false})
			{
				m_keys.add({std::string(exporting ? "file.export" : "file.import") + kind.command,
					exporting ? kind.exportDescription : kind.importDescription,
					[this, kind, exporting](ui::Window& window, Rml::Element* /*zone*/)
					{
						ui::FileDialog dialog;
						dialog.kind = exporting ? ui::FileDialogKind::Save : ui::FileDialogKind::Open;
						dialog.title = m_strings.text(exporting ? "fileDialog.exportKind" : "fileDialog.importKind",
							{{"type", m_strings.text(kind.type)}});
						dialog.filters = {fileFilter(kind.filter, kind.extension), allFilesFilter()};
						if (exporting)
							dialog.location = std::string(kind.name) + "." + kind.extension;
						dialog.parent = window.id();
						m_shell.showFileDialog(dialog,
							[this, kind, exporting, id = window.id()](const ui::FileDialogResult& chosen)
							{
								if (!chosen.error.empty())
									logging::warning("The file dialog failed: {}", chosen.error);
								if (chosen.files.empty())
									return;
								std::filesystem::path file = chosen.files.front();
								if (exporting && file.extension().empty())
									file += std::string(".") + kind.extension;
								// A file that can't be read or written, or one the project refuses, such as a tempo
								// track whose time signatures the locked signature track can't take, says why (#1976).
								m_binding.send(std::string(kind.engine) + (exporting ? ".export" : ".import"),
									{{"path", file.u8string()}},
									[this, id](const engine::Result& result)
									{
										if (!result.ok())
											m_files.showError(id, result.error);
									});
							});
					}});
			}
		}
	}

	void AppUi::setupTrackCommands()
	{
		// Track import and export and track presets (docs/features/track-presets.md).
		addTrackFileCommands();
		// Auto fades (docs/features/fades.md): the project's, or the first selected audio track's.
		m_keys.add({"project.autoFades", "Opens the auto fades dialog for the whole project.",
			[this](ui::Window& window, Rml::Element* /*zone*/) { openAutoFades(window, 0); }});
		// The first selected track of one of the types: other selected tracks don't count.
		const auto firstSelected = [this](std::vector<std::string> types) -> uint64_t
		{
			if (!m_trackList || !m_eventDisplay || !m_eventDisplay->project().is_object())
				return 0;
			const engine::Json& tracks = m_eventDisplay->project().at("tracks");
			for (const uint64_t id : m_trackList->selection())
				for (const engine::Json& track : tracks)
					if (track.at("id") == id &&
						std::find(types.begin(), types.end(), track.at("type").get<std::string>()) != types.end())
						return id;
			return 0;
		};
		// Only audio tracks have auto fades.
		const auto firstAudioTrack = [firstSelected] { return firstSelected({"audio"}); };
		m_keys.add({"track.autoFades", "Opens the auto fades dialog for the first selected audio track.",
			[this, firstAudioTrack](ui::Window& window, Rml::Element* /*zone*/)
			{
				if (const uint64_t track = firstAudioTrack(); track != 0)
					openAutoFades(window, track);
			}});
		m_keys.enableWhen(
			"track.autoFades", [firstAudioTrack](ui::Window&, Rml::Element*) { return firstAudioTrack() != 0; });
		// Transport > MIDI Retrospective Recording > Insert from All MIDI Inputs (reference manual p. 354, #641): into
		// the first selected MIDI or instrument track.
		const auto firstMidiTrack = [firstSelected] { return firstSelected({"midi", "instrument"}); };
		m_keys.add({"track.insertFromAllMidiInputs",
			"Inserts what came in at all MIDI inputs into the first selected MIDI or instrument track.",
			[this, firstMidiTrack](ui::Window&, Rml::Element* /*zone*/)
			{
				if (const uint64_t track = firstMidiTrack(); track != 0)
					m_binding.send("midi.insertRetrospective", {{"track", track}, {"allInputs", true}});
			}});
		m_keys.enableWhen("track.insertFromAllMidiInputs",
			[firstMidiTrack](ui::Window&, Rml::Element*) { return firstMidiTrack() != 0; });
		// New tracks go below the lowest selected track (reference manual p. 198).
		const auto below = [this]
		{
			std::vector<std::pair<std::string, std::string>> attributes;
			if (m_trackList && !m_trackList->selection().empty())
				attributes.emplace_back("below", std::to_string(m_trackList->selection().back()));
			return attributes;
		};
		m_keys.add({"project.addTrack", "Opens the add track dialog.",
			[this, below](ui::Window& window, Rml::Element* /*zone*/)
			{ openOnce(window, "add-track.rml", m_addTrack, below()); }});
		m_keys.bind({"T", "project.addTrack"});
		// Add Sampler Track (reference manual pp. 143-144): the add track dialog's Sampler page.
		m_keys.add({"project.addSamplerTrack", "Opens the add track dialog on its Sampler page.",
			[this, below](ui::Window& window, Rml::Element* /*zone*/)
			{
				std::vector<std::pair<std::string, std::string>> attributes = below();
				attributes.emplace_back("type", "sampler");
				openOnce(window, "add-track.rml", m_addTrack, attributes);
			}});
		// Add Drum Track (reference manual pp. 145-146): the add track dialog's Drum page.
		m_keys.add({"project.addDrumTrack", "Opens the add track dialog on its Drum page.",
			[this, below](ui::Window& window, Rml::Element* /*zone*/)
			{
				std::vector<std::pair<std::string, std::string>> attributes = below();
				attributes.emplace_back("type", "drum");
				openOnce(window, "add-track.rml", m_addTrack, attributes);
			}});
		// Group Track, Effect Track and VCA Track to Selected Tracks (reference manual pp. 546, 554, 517): the add
		// track dialog's page for the new track, which the selected tracks play or send into, or which controls them.
		for (const auto& [id, type, description] :
			{std::tuple{"track.addGroupToSelected", "group",
				 "Opens the add track dialog for a group track that the selected tracks play into."},
				std::tuple{"track.addEffectToSelected", "effect",
					"Opens the add track dialog for an effect track that the selected tracks send to."},
				std::tuple{"track.addVcaToSelected", "vca",
					"Opens the add track dialog for a VCA track that controls a new link group of the selected "
					"tracks' channels."}})
		{
			m_keys.add(
				{id, description, [this, below, type = std::string(type)](ui::Window& window, Rml::Element* /*zone*/)
					{
						std::string tracks;
						for (const uint64_t track : m_trackList ? m_trackList->selection() : std::vector<uint64_t>())
							tracks += (tracks.empty() ? "" : ",") + std::to_string(track);
						std::vector<std::pair<std::string, std::string>> attributes = below();
						attributes.emplace_back("type", type);
						attributes.emplace_back("tracks", tracks);
						openOnce(window, "add-track.rml", m_addTrack, attributes);
					}});
			m_keys.enableWhen(id, [this](ui::Window&, Rml::Element*)
				{ return m_trackList != nullptr && !m_trackList->selection().empty(); });
		}
	}

	void AppUi::setupProjectCommands()
	{
		// Project > Project Colors Setup (docs/features/colors.md).
		m_keys.add({"project.colorsSetup", "Opens the project colors setup dialog, which edits the project's colors.",
			[this](ui::Window& window, Rml::Element* /*zone*/) { openDialog(window, "project-colors.rml"); }});
		// Project > Project Rule Editor (#179, docs/features/project-rules.md): the rule editor's document on the
		// project's tracks, parts and events, which reads and sets the project window's selection with these.
		m_keys.add({"project.ruleEditor",
			"Opens the project rule editor, which finds tracks, parts and events and changes, deletes or selects them.",
			[this](ui::Window& window, Rml::Element* /*zone*/)
			{ openOnce(window, "rule-editor.rml", m_ruleEditor, {{"target", "projectRules"}}); }});
		addConvertTracks();
		m_lua.addFunction("ui.projectSelection",
			[this](const engine::Json& /*parameters*/)
			{
				return engine::Json{{"tracks", m_trackList ? m_trackList->selection() : std::vector<uint64_t>{}},
					{"events", m_eventDisplay ? m_eventDisplay->selection() : std::vector<uint64_t>{}},
					{"markers", m_markerLines ? m_markerLines->selection() : std::vector<uint64_t>{}},
					{"channels", mixerSelection()}};
			});
		m_lua.addFunction("ui.selectAddedTracks",
			[this](const engine::Json& parameters)
			{
				if (m_trackList)
					m_trackList->selectAdded(parameters.at("tracks").get<std::vector<uint64_t>>());
				return engine::Json::object();
			});
		m_lua.addFunction("ui.selectInProject",
			[this](const engine::Json& parameters)
			{
				// An empty Lua table comes as an object.
				const auto ids = [&parameters](const char* key)
				{
					const auto found = parameters.is_object() ? parameters.find(key) : parameters.end();
					return found != parameters.end() && found->is_array() ? found->get<std::vector<uint64_t>>()
																		  : std::vector<uint64_t>{};
				};
				if (m_trackList)
					m_trackList->select(ids("tracks"));
				const std::vector<uint64_t> events = ids("events");
				if (m_eventDisplay)
					m_eventDisplay->select(events);
				// The project window selects events or markers: markers when no events are given.
				if (m_markerLines)
					m_markerLines->pick(events.empty() ? ids("markers") : std::vector<uint64_t>{});
				return engine::Json::object();
			});
		// For documents' buttons and menu items: gnubase.ui.command{command = "project.addTrack"} runs a key command
		// as its keys would, in the window of the document that called it (callingWindow), else the main window. A
		// command that doesn't exist or parameters it doesn't take are a Lua error at the call (KeyCommands::check), in
		// users' scripts too, instead of an engine error later or parameters a UI command drops (#669).
		m_lua.addFunction("ui.command",
			[this](const engine::Json& parameters)
			{
				const auto command = parameters.find("command");
				if (!parameters.is_object() || command == parameters.end() || !command->is_string())
					throw std::invalid_argument("ui.command needs a table with a command, the name of a key command");
				for (const auto& item : parameters.items())
					if (item.key() != "command" && item.key() != "parameters")
						throw std::invalid_argument("ui.command takes a command and its parameters, not " + item.key());
				const engine::Json commandParameters = parameters.value("parameters", engine::Json::object());
				m_keys.check(command->get<std::string>(), commandParameters);
				m_keys.run(command->get<std::string>(), commandParameters, callingWindow(), nullptr);
				return engine::Json::object();
			});
		// Opens the confirmation dialog (resources/ui/confirm.rml) over the calling document: the caller sets the
		// global ConfirmDialog to {title, message, ok, onOk} first, and the dialog runs onOk only for OK, not for
		// Cancel.
		m_lua.addFunction("ui.confirm",
			[this](const engine::Json&)
			{
				openDialog(callingWindow(), "confirm.rml");
				return engine::Json::object();
			});
		// Opens a dialog document over the calling document, as openDialog does: gnubase.ui.openDialog{name =
		// "cue-value.rml", mode = "sends", slot = "1", all = "false"} shows resources/ui/cue-value.rml in the window of
		// the document that called it, with the table's other members as the document's attributes for its Lua, each a
		// string, a number or a boolean. The name is a file in resources/ui, not a path.
		const auto openNamedDialog = [this](const char* caller, ui::Window& window, const engine::Json& parameters)
		{
			if (!parameters.is_object() || !parameters.contains("name") || !parameters.at("name").is_string())
				throw std::invalid_argument(std::string(caller) + " needs a table with a string name");
			const std::string name = parameters.at("name").get<std::string>();
			if (name.find_first_of("/\\") != std::string::npos || name.find("..") != std::string::npos)
				throw std::invalid_argument(
					std::string(caller) + "'s name is a file in resources/ui, not a path: " + name);
			std::vector<std::pair<std::string, std::string>> attributes;
			for (const auto& item : parameters.items())
			{
				if (item.key() == "name")
					continue;
				const engine::Json& value = item.value();
				if (!value.is_string() && !value.is_number() && !value.is_boolean())
					throw std::invalid_argument(std::string(caller) +
						" takes a name and string, number or boolean attributes, not " + item.key() +
						" of another type");
				attributes.emplace_back(item.key(), value.is_string() ? value.get<std::string>() : value.dump());
			}
			openDialog(window, name.c_str(), attributes);
		};
		m_lua.addFunction("ui.openDialog",
			[this, openNamedDialog](const engine::Json& parameters)
			{
				openNamedDialog("ui.openDialog", callingWindow(), parameters);
				return engine::Json::object();
			});
		// The same in the project window, for a dialog that a small window such as the plugin editor's header opens.
		m_lua.addFunction("ui.openMainDialog",
			[this, openNamedDialog](const engine::Json& parameters)
			{
				openNamedDialog("ui.openMainDialog", m_main, parameters);
				return engine::Json::object();
			});
		// Switch to Generic Editor (reference manual p. 565): closes the plugin's own editor and opens its generic
		// control panel instead, the channel settings window's insert controller panel or the instrument panel.
		m_lua.addFunction("ui.switchToGenericEditor",
			[this](const engine::Json& parameters)
			{
				const uint64_t slot = parameters.at("slot").get<uint64_t>();
				m_shell.post(
					[this, slot]
					{
						if (m_eventDisplay == nullptr || !m_eventDisplay->project().is_object())
							return;
						const engine::Json& project = m_eventDisplay->project();
						bool instrument = false;
						bool found = false;
						uint64_t effectOf = 0;
						for (const engine::Json& each : project.value("slots", engine::Json::array()))
							if (each.value("id", uint64_t{0}) == slot)
							{
								const uint64_t channel = each.value("channel", uint64_t{0});
								for (const engine::Json& track : project.value("tracks", engine::Json::array()))
									if (track.value("channel", uint64_t{0}) == channel)
										effectOf = track.value("id", uint64_t{0});
								found = true;
								break;
							}
						if (!found)
							for (const engine::Json& each : project.value("channels", engine::Json::array()))
								if (each.value("id", uint64_t{0}) == slot &&
									!each.value("instrument", std::string()).empty())
								{
									instrument = true;
									found = true;
									break;
								}
						if (!found || (effectOf == 0 && !instrument))
							return;
						m_binding.send("plugin.closeEditor", {{"slot", slot}}, [](const engine::Result&) {});
						openGenericPanel(slot, instrument ? 0 : effectOf);
					});
				return engine::Json::object();
			});
		// The ADM authoring window's Export ADM File (reference manual pp. 850, 1547, docs/features/object-audio.md):
		// the OS's save dialog, then the authoring document (resources/ui/adm-authoring.rml) in the calling window gets
		// the file's path in its attribute file and the event admexportchosen, which runs adm.export with structure.
		m_lua.addFunction("ui.chooseAdmExportFile",
			[this](const engine::Json&)
			{
				ui::FileDialog dialog;
				dialog.kind = ui::FileDialogKind::Save;
				dialog.title = m_strings.text("adm.exportFile");
				dialog.filters = {fileFilter("fileDialog.admWaveFiles", "wav")};
				dialog.location = "ADM.wav";
				chooseDocumentFile(std::move(dialog), "adm-authoring", "admexportchosen");
				return engine::Json::object();
			});
		addOpenProjectFunction();
		for (const ProjectCommand& command : g_projectCommands)
		{
			// Left and Right play the note they select with Acoustic Feedback while they are held.
			std::function<void()> release;
			if (std::string_view(command.id) == "edit.selectPrevious" ||
				std::string_view(command.id) == "edit.selectNext")
				release = [this] { stopEditorSounds(); };
			m_keys.add({command.id, command.description,
				[this, id = std::string(command.id)](ui::Window& window, Rml::Element* zone)
				{ runProjectCommand(id, window, zone); }, release});
			// Those that only edit the selection range wait for one, and paste for something copied
			// (EventDisplay::canRun).
			m_keys.enableWhen(command.id, [this, id = std::string(command.id)](ui::Window& window, Rml::Element* zone)
				{ return projectCommandEnabled(id, window, zone); });
			if (command.keys != nullptr)
			{
				m_keys.bind({command.keys, command.id, engine::Json::object(), "project"});
				// In the MIDI editors' zones too, also in the editor window, which has no zone of the project window's
				// around them; the handler and enableWhen above act on the focused editor.
				for (const bool list : {false, true})
					if (bindInEditor(command.id, list))
						m_keys.bind(
							{command.keys, command.id, engine::Json::object(), list ? "listEditor" : "keyEditor"});
				// F switches the focused key, drum or audio part editor's own auto-scroll (pp. 316, 1192, 693-694).
				if (std::string(command.id) == "view.autoScroll")
					for (const char* zone : {"keyEditor", "controllerLanes", "audioPartEditor", "tempoEditor"})
						m_keys.bind({command.keys, command.id, engine::Json::object(), zone});
				// The nudge keys and Snap On/Off work in the audio part editor too (pp. 62, 105, 1567): the nudge
				// commands act on its selected events (runProjectCommand), Snap On/Off on the project.
				if (ui::AudioPartEditor::nudgeAction(command.id) || ui::AudioPartEditor::zoomAction(command.id) ||
					ui::AudioPartEditor::zoomVerticalAction(command.id) || std::string(command.id) == "edit.snap")
					m_keys.bind({command.keys, command.id, engine::Json::object(), "audioPartEditor"});
				// The tools' keys choose them in the audio part editor too (pp. 65, 694-695).
				if (std::string_view(command.id).rfind("tool.", 0) == 0)
					m_keys.bind({command.keys, command.id, engine::Json::object(), "audioPartEditor"});
				// The zoom keys work in the sample editor (pp. 101, 623) and the tempo track editor too.
				if (ui::AudioPartEditor::zoomAction(command.id))
					for (const char* zone : {"sampleEditor", "tempoEditor"})
						m_keys.bind({command.keys, command.id, engine::Json::object(), zone});
				if (ui::SampleEditor::isProcessCommand(command.id))
				{
					const std::string sampleCommand = "sampleEditor." + std::string(command.id).substr(5);
					m_keys.add({sampleCommand, "Processes the selected clip range in the sample editor.",
						[this, operation = std::string(command.id).substr(5)](ui::Window& window, Rml::Element*)
						{
							if (window.id() == m_sampleEditor.window && m_sampleEditor.editor)
								m_sampleEditor.editor->process(operation);
						}});
					m_keys.enableWhen(sampleCommand,
						[this](ui::Window& window, Rml::Element*)
						{
							return window.id() == m_sampleEditor.window && m_sampleEditor.editor &&
								m_sampleEditor.editor->canProcess();
						});
					m_keys.bind({command.keys, sampleCommand, engine::Json::object(), "sampleEditor"});
				}
			}
		}
	}

	void AppUi::setupTrackKeys()
	{
		m_keys.bind({"Backspace", "edit.delete", engine::Json::object(), "project"});
		// In the pool, also with the focus on its tab, Delete is for its clips (#2885): runProjectCommand gets the
		// zone.
		for (const char* zone : {"pool", "lower"})
			for (const char* keys : {"Delete", "Backspace"})
				m_keys.bind({keys, "edit.delete", engine::Json::object(), zone});
		addAudioFunctions();
		addAudioProcesses();
		addExtensions();
		addHarmonyVoices();
		m_keys.bind({"Backspace", "sampleEditor.delete", engine::Json::object(), "sampleEditor"});
		for (const ProjectCommand& command : g_trackCommands)
		{
			const std::string id = command.id;
			if (id == "track.controlsSettings")
				m_keys.add({command.id, command.description,
					[this](ui::Window& window, Rml::Element* /*zone*/) { openDialog(window, "track-controls.rml"); }});
			else
				m_keys.add({command.id, command.description,
					[this, id = std::string(command.id)](ui::Window& window, Rml::Element*)
					{
						if (!m_trackList)
							return;
						m_trackList->actions().at(id)();
						// The question about tracks that aren't empty is in the project window, which may be behind
						// the window the key was pressed in.
						if (id == "track.removeSelected" && m_trackList->asksToRemove() && window.id() != m_main.id())
							m_shell.raise(m_main.id());
					}});
			// The commands for selected tracks wait for a selection, Enable and Disable Group Channel for a selected
			// folder they change.
			const bool selected =
				id.find("Selected") != std::string::npos || id == "track.rename" || id == "track.toggleFolding";
			if (id == "track.enableSelectedGroupChannels" || id == "track.disableSelectedGroupChannels")
				m_keys.enableWhen(command.id,
					[this, off = id == "track.disableSelectedGroupChannels"](ui::Window&, Rml::Element*)
					{ return m_trackList != nullptr && m_trackList->selectsFolder(off); });
			else if (id.find("Automation") != std::string::npos && id.find("Selected") != std::string::npos)
				// Copy and Paste Automation of Selected Tracks or Parameters wait for their selection, the paste
				// commands for copied automation too (docs/features/copy-automation.md).
				m_keys.enableWhen(command.id,
					[this, parameters = id.find("SelectedParameters") != std::string::npos,
						paste = id.find("paste") != std::string::npos](ui::Window&, Rml::Element*)
					{
						return m_trackList != nullptr && (!paste || m_trackList->automationCopied()) &&
							!(parameters ? m_trackList->selectedLanes(paste) : m_trackList->selectedRows()).empty();
					});
			else if (id == "track.renderSelected" || id == "track.renderSettings")
				// Also for selected events and parts or a selection range (reference manual pp. 1474-1477).
				m_keys.enableWhen(command.id,
					[this](ui::Window&, Rml::Element*)
					{
						return m_trackList != nullptr &&
							(!m_trackList->selection().empty() ||
								(m_eventDisplay &&
									(!m_eventDisplay->selection().empty() || m_eventDisplay->range().has_value())));
					});
			else if (id == "automation.selectAllEvents")
				m_keys.enableWhen(command.id, [this](ui::Window&, Rml::Element*)
					{ return m_trackList != nullptr && !m_trackList->selectedLanes().empty(); });
			else if (id == "track.setRecordFolderSelected")
				m_keys.enableWhen(command.id, [this](ui::Window&, Rml::Element*)
					{ return m_trackList != nullptr && m_trackList->selectsType("audio"); });
			else if (id == "track.pasteAutomationAll")
				m_keys.enableWhen(command.id, [this](ui::Window&, Rml::Element*)
					{ return m_trackList != nullptr && m_trackList->automationCopied(); });
			else
				// Renaming and the automation functions take the rows of busses too (#2761).
				m_keys.enableWhen(command.id,
					[this, selected, rows = id == "track.rename" || id.rfind("automation.", 0) == 0](
						ui::Window&, Rml::Element*)
					{
						return m_trackList != nullptr &&
							(!selected || !(rows ? m_trackList->selectedRows() : m_trackList->selection()).empty());
					});
			if (command.keys != nullptr)
				m_keys.bind({command.keys, command.id, engine::Json::object(), "project"});
		}
		// Not in the project zone: a key the user gave either works everywhere and has to replace this one.
		m_keys.bind({"Shift+Delete", "track.removeSelected"});
		// Not where something else is selected and deleted, such as notes, clips or pads: the user would mean that.
		m_keys.keepDefaultKeysOut("track.removeSelected",
			[this](const ui::Window& window, const Rml::Element* focus)
			{
				for (const ui::WindowId own :
					{m_editor.window, m_sampleEditor.window, m_tempoWindow, m_arrangerWindow, m_settingsWindow})
					if (window.id() == own)
						return true;
				for (const Rml::Element* element = focus; element != nullptr; element = element->GetParentNode())
				{
					const auto panel = element->GetAttribute<Rml::String>("panel", "");
					if (panel == "editor" || panel == "pool" || panel == "chordPads" || panel == "sampler" ||
						element->GetAttribute<Rml::String>("focuszone", "") == "inPlace")
						return true;
				}
				return false;
			});
		for (const ProjectCommand& command : g_trackVersionCommands)
		{
			m_keys.add(
				{command.id, command.description, [this, id = std::string(command.id)](ui::Window&, Rml::Element*)
					{
						if (m_trackList)
							m_trackList->actions().at(id)();
					}});
			// They work on the selected audio, instrument and MIDI tracks.
			m_keys.enableWhen(command.id, [this](ui::Window&, Rml::Element*)
				{ return m_trackList != nullptr && m_trackList->selectsVersions(); });
			if (command.keys != nullptr)
				m_keys.bind({command.keys, command.id, engine::Json::object(), "project"});
		}

		// Set Root Key for Unassigned Events in the context menu of the transpose track (reference manual p. 416).
		m_keys.enableWhen("transpose.assignRootKey",
			[this](ui::Window&, Rml::Element*)
			{
				return m_trackList != nullptr && m_trackList->selectsType("transpose") && m_eventDisplay != nullptr &&
					m_eventDisplay->project().is_object() &&
					!m_eventDisplay->project().value("rootKey", std::string()).empty();
			});

		// The Transport menu's record modes show the one that is set (#531); Lock and Unlock Record stay commands.
		m_transportChanged.emplace(
			m_binding.on("transport.changed", [this](const engine::Event& event) { m_transport = event.data; }));
		m_binding.send("transport.get", engine::Json::object(),
			[this](const engine::Result& result)
			{
				if (result.ok())
					m_transport = result.value;
			});
		m_keys.checkWhen("transport.set",
			[this](const engine::Json& parameters)
			{
				if (parameters.size() != 1 || !m_transport.is_object())
					return false;
				const std::string key = parameters.begin().key();
				return (key == "audioRecordMode" || key == "midiRecordMode" || key == "midiCycleRecordMode" ||
						   key == "recordMode" || key == "recordStart" || key == "startMode") &&
					m_transport.value(key, engine::Json()) == parameters.begin().value();
			});
		// Play Project Range acts on the project window's current selection.
		m_keys.enableWhen("transport.playProjectRange",
			[this](ui::Window&, Rml::Element*) { return m_eventDisplay != nullptr && m_eventDisplay->hasSelection(); });

		// Use Pre-roll and Use Post-roll (#583), Return to Start Position on Stop and Video Follows Editing show
		// whether they are on.
		m_keys.checkWhen("transport.toggle",
			[this](const engine::Json& parameters)
			{
				const std::string setting = parameters.value("setting", "");
				return (setting == "preRoll" || setting == "postRoll" || setting == "returnToStart" ||
						   setting == "videoFollowsEditing") &&
					m_transport.is_object() && m_transport.value(setting, false);
			});

		// The project synchronization setup (#197, reference manual pp. 1507-1513).
		m_syncChanged.emplace(m_binding.on("sync.changed", [this](const engine::Event& event)
			{ m_externalSync = event.data.at("sources").at("externalSync").get<bool>(); }));
		m_binding.send("sync.get", engine::Json::object(),
			[this](const engine::Result& result)
			{
				if (result.ok())
					m_externalSync = result.value.at("sources").at("externalSync").get<bool>();
			});
		m_keys.add({"sync.toggleExternal", "Switches external synchronization on or off (Activate External Sync).",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/)
			{ m_binding.send("sync.set", {{"sources", {{"externalSync", !m_externalSync}}}}); }});
		m_keys.checkWhen("sync.toggleExternal", [this](const engine::Json&) { return m_externalSync; });
		m_keys.add({"window.syncSetup", "Opens the project synchronization setup: what the project follows and sends.",
			[this](ui::Window& window, Rml::Element* /*zone*/) { openOnce(window, "sync-setup.rml", m_syncSetup); }});
		m_keys.add({"window.mmcMaster", "Opens or closes the MMC Master Panel, which controls an external machine.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/) { m_shell.post([this] { toggleMmcMaster(); }); }});

		// Ableton Link (#1853): the Transport menu's switches show what is on.
		m_linkChanged.emplace(
			m_binding.on("link.changed", [this](const engine::Event& event) { m_link = event.data; }));
		m_binding.send("link.get", engine::Json::object(),
			[this](const engine::Result& result)
			{
				if (result.ok())
					m_link = result.value;
			});
		for (const auto& [command, description, setting] :
			{std::tuple{"link.toggle", "Switches Ableton Link on or off.", "enabled"},
				std::tuple{
					"link.toggleStartStopSync", "Switches Ableton Link's start/stop sync on or off.", "startStopSync"}})
		{
			m_keys.add({command, description,
				[this, key = std::string(setting)](ui::Window& /*window*/, Rml::Element* /*zone*/)
				{ m_binding.send("link.set", {{key, !m_link.value(key, false)}}); }});
			m_keys.checkWhen(
				command, [this, key = std::string(setting)](const engine::Json&) { return m_link.value(key, false); });
		}

		// Undo and Redo in the menus while the history has a step to undo or redo.
		m_keys.enableWhen("history.undo", [this](ui::Window&, Rml::Element*) { return m_canUndo; });
		m_keys.enableWhen("history.redo", [this](ui::Window&, Rml::Element*) { return m_canRedo; });
		m_binding.send("history.get", engine::Json::object(),
			[this](const engine::Result& result)
			{
				if (!result.ok())
					return;
				const auto position = result.value.at("position").get<size_t>();
				m_canUndo = position > 0;
				m_canRedo = position < result.value.at("steps").size();
			});
		// What the automation plays at the cursor already; the binding hands it on as the event automation.values.
		m_binding.send("automation.values");

		watchLockRecord();
		followGenericRemote();
		followMackieControl();
		// The status line's remaining record time changes as the disk fills up, also by other programs.
		m_shell.every(std::chrono::seconds(1), [this] { updateStatusLines(); });
	}

	void AppUi::setupTransportKeys()
	{
		// The transport controls' commands (docs/features/transport-bar.md); the engine's transport commands have
		// their keys in the default key map.
		m_keys.add({"window.transportPanel", "Shows or hides the transport panel.",
			[this](ui::Window&, Rml::Element*) { toggleTransportPanel(); }});
		m_keys.bind({"F2", "window.transportPanel"});
		m_keys.add({"window.maxRecordTime",
			"Shows or hides the Max. Record Time window: the remaining record time, as the status line shows it "
			"(reference manual p. 356).",
			[this](ui::Window&, Rml::Element*) { toggleMaxRecordTime(); }});
		m_keys.add({"window.timeDisplay", "Shows or hides the time display window.",
			[this](ui::Window&, Rml::Element*) { toggleTimeDisplay(); }});
		m_keys.add({"time.exchangeFormats", "Switches the primary and the secondary time format of the transport bar.",
			[this](ui::Window&, Rml::Element*)
			{
				if (const std::shared_ptr<ui::TransportControls> floating = m_floatingTransportBar.lock())
					floating->exchangeFormats();
				else if (m_transportBar)
					m_transportBar->exchangeFormats();
				else if (m_transportPanel.controls)
					m_transportPanel.controls->exchangeFormats();
			}});
		m_keys.bind({".", "time.exchangeFormats"});
		m_keys.bind({"Mod+Num-", "locate.nudgeCursorLeft"});
		m_keys.bind({"Mod+Num+", "locate.nudgeCursorRight"});
		// Rewind and Forward, and their fast variants, wind while held (reference manual pp. 297, 300, 1571).
		struct Wind
		{
			const char* id;
			const char* description;
			double step;
			const char* keys;
		};
		for (const Wind& wind :
			{Wind{"wind.rewind", "Moves the project cursor back, winding while held.", -1.0, "Num-"},
				Wind{"wind.forward", "Moves the project cursor on, winding while held.", 1.0, "Num+"},
				Wind{
					"wind.fastRewind", "Moves the project cursor back faster, winding while held.", -4.0, "Shift+Num-"},
				Wind{"wind.fastForward", "Moves the project cursor on faster, winding while held.", 4.0, "Shift+Num+"}})
		{
			m_keys.add({wind.id, wind.description,
				[this, id = std::string(wind.id), step = wind.step](ui::Window&, Rml::Element*)
				{ m_winding.start(id, step); }, [this, id = std::string(wind.id)] { m_winding.stop(id); }});
			m_keys.bind({wind.keys, wind.id});
		}
		m_shell.eachStep([this] { return m_winding.step(); });
		m_shell.onUiScale([this](float before, float after) { scaleTimeDisplay(before, after); });
		// The help panel follows the mouse in every window, also those opened later.
		m_shell.afterUpdate(
			[this](ui::Window& window)
			{
				m_contextHelp.watch(window);
				return false;
			});
		// A header's window gets its bounds back once no menu is open in it, which had it grow (#69, as a floating
		// strip's, #2443).
		m_shell.afterUpdate(
			[this](ui::Window& window)
			{
				bool changed = false;
				for (auto& [slot, header] : m_pluginEditorHeaders)
				{
					if (!header.normal || header.window != window.id())
						continue;
					Rml::Context& context = window.context();
					Rml::ElementDocument* document = context.GetNumDocuments() > 0 ? context.GetDocument(0) : nullptr;
					if (document != nullptr && document->QuerySelector("menu.open") != nullptr)
						continue;
					m_shell.setBounds(header.window, *header.normal, false);
					header.normal.reset();
					changed = true;
				}
				return changed;
			});
		// A host menu popup whose menu closed (a click outside it within its window) tells the engine and closes its
		// window.
		m_shell.afterUpdate(
			[this](ui::Window& window)
			{
				if (m_pluginHostMenu && m_pluginHostMenu->window == window.id())
				{
					const Rml::Element* menu = m_pluginHostMenu->menu.get();
					if (menu == nullptr || !menu->IsClassSet("open"))
					{
						const uint64_t slot = m_pluginHostMenu->slot;
						const uint32_t popup = m_pluginHostMenu->popup;
						m_shell.post(
							[this, slot, popup]
							{
								if (m_pluginHostMenu && m_pluginHostMenu->slot == slot &&
									m_pluginHostMenu->popup == popup)
									closePluginHostMenu(true);
							});
					}
				}
				return false;
			});
		// A press in another window of GNUbase's, or in an editor's frame, which its host process reports: it closes
		// the menus the headers have open, as a click outside them would (#69).
		m_shell.onInput(
			[this](ui::Window& window)
			{
				closePluginEditorHeaderMenus(window.id());
				if (m_pluginHostMenu && m_pluginHostMenu->window != window.id())
					closePluginHostMenu(true);
			});
		// The MIDI editors render before their layout and keep their width when their window or zone resizes: their
		// expression lines follow the width the update of their own window gave them (#1671), not the box another
		// window's update finds before theirs is laid out again (#1768). The in-place editors' setTimeRange does so as
		// the project window scrolls and zooms.
		m_shell.afterUpdate(
			[this](ui::Window& window)
			{
				bool changed = false;
				for (ui::MidiEditor* editor : {editorWindow(), lowerZoneEditor()})
					if (ui::KeyEditor* keys = editor != nullptr ? editor->keyEditor() : nullptr)
						changed = keys->fitLines(window.context()) || changed;
				if (m_inPlace)
					for (const uint64_t track : m_inPlace->tracks())
						if (ui::KeyEditor* keys = m_inPlace->keyEditor(track))
							changed = keys->fitLines(window.context()) || changed;
				return changed;
			});
		// Reset All in its setup pane makes the transport panel follow its sections again (#1612).
		m_docking.onReset(
			[this](const std::string& window, const std::string&)
			{
				if (window == "transportPanel")
					m_panelFit.reset();
			});
		// The time display window's context menu (reference manual p. 313).
		m_keys.add({"timeDisplay.beatCountOnly",
			"Shows only the beat in its bar in the time display window, or the whole position again.",
			[this](ui::Window&, Rml::Element*)
			{
				if (timeDisplay() != nullptr && m_timeDisplay.controls)
					m_timeDisplay.controls->toggleBeatCountOnly();
			}});
		for (const int steps : {1, -1})
			m_keys.add({steps > 0 ? "timeDisplay.increaseSize" : "timeDisplay.decreaseSize",
				steps > 0 ? "Makes the time display window and its digits larger."
						  : "Makes the time display window and its digits smaller.",
				[this, steps](ui::Window&, Rml::Element*)
				{
					if (timeDisplay() != nullptr && m_timeDisplay.controls)
						m_timeDisplay.controls->resize(steps);
				}});
		for (const char* command :
			{"timeDisplay.beatCountOnly", "timeDisplay.increaseSize", "timeDisplay.decreaseSize"})
			m_keys.enableWhen(command, [this](ui::Window&, Rml::Element*) { return timeDisplay() != nullptr; });
		// Go to Previous Marker/Zero and Next Marker/Project End: to the project start or end without a marker.
		for (const bool next : {false, true})
			m_keys.add({next ? "locate.nextMarker" : "locate.previousMarker",
				next ? "Moves the project cursor to the next marker, or to the project end if there is none."
					 : "Moves the project cursor to the previous marker, or to the project start if there is none.",
				[this, next](ui::Window&, Rml::Element*)
				{
					m_binding.send(next ? "marker.locateNext" : "marker.locatePrevious", engine::Json::object(),
						[this, next](const engine::Result& result)
						{
							if (!result.ok() || result.value.at("marker").is_null())
								m_binding.send("transport.locate", {{"target", next ? "projectEnd" : "projectStart"}});
						});
				}});
		// Locate Selection Start and End, and Locate Next and Previous Event on the selected tracks (reference manual
		// p. 302), with the reference's keys (p. 1571).
		for (const bool start : {true, false})
		{
			const char* id = start ? "locate.selectionStart" : "locate.selectionEnd";
			m_keys.add({id,
				start ? "Moves the project cursor to the start of the selection range or the selected events."
					  : "Moves the project cursor to the end of the selection range or the selected events.",
				[this, start](ui::Window&, Rml::Element*)
				{
					if (m_eventDisplay != nullptr && m_eventDisplay->hasSelection())
						m_binding.send("transport.locate", {{"target", start ? "selectionStart" : "selectionEnd"}});
				}});
			m_keys.enableWhen(id, [this](ui::Window&, Rml::Element*)
				{ return m_eventDisplay != nullptr && m_eventDisplay->hasSelection(); });
		}
		m_keys.bind({"L", "locate.selectionStart"});
		for (const bool next : {true, false})
		{
			const char* id = next ? "locate.nextEvent" : "locate.previousEvent";
			m_keys.add({id,
				next ? "Moves the project cursor to the next start or end of an event on the selected tracks."
					 : "Moves the project cursor to the previous start or end of an event on the selected tracks.",
				[this, next](ui::Window&, Rml::Element*)
				{
					if (m_trackList && !m_trackList->selection().empty())
						m_binding.send(
							next ? "event.locateNext" : "event.locatePrevious", {{"tracks", m_trackList->selection()}});
				}});
			m_keys.enableWhen(
				id, [this](ui::Window&, Rml::Element*) { return m_trackList && !m_trackList->selection().empty(); });
			m_keys.bind({next ? "N" : "B", id});
		}
		for (const EnterCommand& command : g_enterCommands)
		{
			m_keys.add({command.id, command.description,
				[this, field = std::string(command.field)](ui::Window&, Rml::Element*) { enter(field); }});
			m_keys.bind({command.keys, command.id});
		}
	}

	void AppUi::showAudioFallback(const engine::Json& failure, const engine::Json& device)
	{
		if (!failure.is_object())
			return;
		// Studio Setup's message line already says which device couldn't be used and what plays instead.
		if (auto* setup = dynamic_cast<Rml::ElementDocument*>(m_studioSetup.get());
			setup != nullptr && setup->GetParentNode() != nullptr && setup->IsVisible())
			return;
		const std::string backend = failure.value("backend", std::string());
		const std::string id = failure.value("device", std::string());
		const std::string reason = failure.value("reason", std::string());
		std::string instead = "the dummy device";
		if (device.is_object() && device.value("backend", std::string()) != "dummy")
		{
			std::string name = device.value("name", std::string());
			if (name.empty())
				name = device.value("id", std::string());
			instead = device.value("backend", std::string()) + " - " + name;
		}
		const std::string message = "Cannot use " + backend + (id.empty() ? "" : " - " + id) + ": " + reason + "; " +
			instead + " plays instead";
		m_files.showNotice(m_main.id(), "notices.audioDevice", message);
	}

	void AppUi::showKeyCommandsError(
		ui::WindowId window, const std::string& title, const std::string& titleId, const std::string& error)
	{
		if (!error.empty())
			logging::warning("{}: {}", title, error);
		Rml::Element* document = m_keyDialog.get();
		Rml::Element* message = document != nullptr && document->GetParentNode() != nullptr && document->IsVisible()
			? document->GetElementById("keycommands-message")
			: nullptr;
		if (message != nullptr)
			message->SetInnerRML(Rml::StringUtilities::EncodeRml(error));
		else if (!error.empty())
			m_files.showNotice(window, titleId, error);
	}

	// The movable strips (#1322): the transport bar can dock at the project window's top or bottom, or float in a
	// window of its own, where create fills it as showProject fills the docked one.
	void AppUi::addPool()
	{
		// The pool (reference manual pp. 739-760, docs/features/pool.md), a window of its own there. Its file dialogs
		// belong to the window it shows in, and it reads the pool only while it shows.
		m_docking.add({"pool", "panel.pool", "project", "lower", [this](Rml::Element& element)
			{
				auto pool = std::make_shared<ui::PoolPanel>(
					m_binding, m_strings, element,
					[this](const std::string& command)
					{
						ui::Window* window = m_docking.windowOf("pool");
						m_keys.run(command, engine::Json::object(), window != nullptr ? *window : m_main, nullptr);
					},
					[this] { return m_docking.showing("pool"); });
				pool->onClipDrop([this](const std::vector<uint64_t>& clips, float x, float y, bool shift)
					{ dropPoolClips(clips, x, y, shift); });
				pool->onClipOpen(
					[this](uint64_t clip)
					{
						const auto events =
							m_eventDisplay ? m_eventDisplay->eventsPlaying({clip}) : std::vector<const engine::Json*>();
						if (events.empty())
							return false;
						openSampleEditor(events.front()->at("id").get<uint64_t>());
						return true;
					});
				m_pool = pool;
				return pool;
			}});
	}

	void AppUi::addStrips()
	{
		// The project window's strips dock at its top or bottom (#1322) and float in windows of their own, their
		// context menus getting the dock items from the docking system. A floating toolbar's controls are the ones its
		// own window's document has, which fillFloatingToolbar fills.
		m_docking.addStrip({"toolbar", "project", "windowLayout.toolbar", [this](Rml::Element& element)
			{
				auto floating = std::make_shared<FloatingToolbar>();
				floating->element = element.GetObserverPtr();
				m_floatingToolbar = floating;
				fillFloatingToolbar();
				return floating;
			}});
		m_docking.addStrip({"infoLine", "project", "windowLayout.infoLine", [this](Rml::Element& element)
			{
				auto floating = std::make_shared<FloatingInfoLine>();
				floating->element = element.GetObserverPtr();
				m_floatingInfoLine = floating;
				fillFloatingInfoLine();
				return floating;
			}});
		m_docking.addStrip({"statusLine", "project", "windowLayout.statusLine", [this](Rml::Element& element)
			{
				// Its fields, which the docking system copied from the docked status line.
				auto line = std::make_shared<ui::StatusLine>(m_binding, m_strings, element);
				m_floatingStatusLine = line;
				return line;
			}});
		m_docking.addStrip({"transportBar", "project", "windowLayout.transportBar", [this](Rml::Element& element)
			{
				ui::Window* window = nullptr;
				for (ui::Window* each : m_shell.windows())
					if (&each->context() == element.GetContext())
						window = each;
				std::shared_ptr<ui::TransportControls> controls =
					transportControls(element, window != nullptr ? *window : m_main, true);
				m_floatingTransportBar = controls;
				return controls;
			}});
	}

	void AppUi::updateInfoLines()
	{
		if (m_infoLine)
			m_infoLine->update();
		if (const std::shared_ptr<FloatingInfoLine> floating = m_floatingInfoLine.lock(); floating && floating->line)
			floating->line->update();
	}

	void AppUi::updateStatusLines()
	{
		if (m_statusLine)
			m_statusLine->update();
		if (const std::shared_ptr<ui::StatusLine> floating = m_floatingStatusLine.lock())
			floating->update();
		if (m_maxRecordTime)
			m_maxRecordTime->update();
	}

	void AppUi::fillFloatingToolbar()
	{
		const std::shared_ptr<FloatingToolbar> floating = m_floatingToolbar.lock();
		if (!floating || !floating->element || !m_eventDisplay)
			return;
		Rml::Element& toolbar = *floating->element.get();
		Rml::ElementDocument* document = toolbar.GetOwnerDocument();
		if (document == nullptr)
			return;
		// The quantize panel of its section, the color menu of its color button, and the track visibility
		// configurations of its menu, in the toolbar's own window's document.
		if (!floating->quantize)
			if (Rml::Element* quantize = document->GetElementById("toolbar-quantize"))
				floating->quantize = std::make_unique<ui::QuantizePanel>(m_binding, m_strings, *quantize,
					ui::QuantizePanel::Layout::Toolbar, [this](const std::string& command)
					{ m_keys.run(command, engine::Json::object(), m_main, nullptr); });
		if (!floating->colorMenu)
			floating->colorMenu = std::make_unique<ui::ColorMenu>([this] { return m_eventDisplay.get(); },
				[this] { return m_trackList.get(); }, m_binding, m_strings, *document);
		if (!floating->trackVisibility)
			floating->trackVisibility = std::make_unique<ui::TrackVisibility>(m_binding, *document, m_strings);
		m_eventDisplay->addToolbar(toolbar);
	}

	void AppUi::fillFloatingInfoLine()
	{
		const std::shared_ptr<FloatingInfoLine> floating = m_floatingInfoLine.lock();
		if (!floating || !floating->element || !m_eventDisplay)
			return;
		floating->line =
			std::make_unique<ui::InfoLine>(*m_eventDisplay, m_binding, m_strings, *floating->element.get());
		floating->line->followMarkers(
			[this] { return m_markerLines != nullptr ? m_markerLines->selection() : std::vector<uint64_t>(); });
		floating->line->followArranger(
			[this] { return m_arrangerLane != nullptr ? m_arrangerLane->selection() : std::vector<uint64_t>(); });
		floating->line->followChords([this] { return selectedChordEvents(); });
		floating->line->followSignatures([this]
			{ return m_signatureLane != nullptr ? m_signatureLane->row().selection() : std::vector<int64_t>(); });
		floating->line->setExtension([this](const std::string& choice) { chooseEventExtension(choice); });
		m_docking.arrangeSections(*floating->element.get());
	}

	void AppUi::addKeyCommandsDialog()
	{
		// The key commands dialog (#161, docs/features/key-commands.md, reference manual pp. 1554-1559), which
		// Edit > Key Commands opens.
		m_keys.add({"window.keyCommands",
			"Opens the settings window on the key commands, which assign keys to commands, with macros and key "
			"commands "
			"presets.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/) { openSettings("keyCommands"); }});
		// Its Import and Export: the OS's file dialog, then keyCommands.import or keyCommands.export.
		for (const bool exporting : {false, true})
			m_keys.add({exporting ? "keyCommands.exportFile" : "keyCommands.importFile",
				exporting ? "Exports the key commands and macros into a key commands file that the user chooses."
						  : "Imports a key commands file that the user chooses as a key commands preset.",
				[this, exporting](ui::Window& window, Rml::Element* /*zone*/)
				{
					ui::FileDialog dialog;
					dialog.kind = exporting ? ui::FileDialogKind::Save : ui::FileDialogKind::Open;
					dialog.title =
						m_strings.text(exporting ? "fileDialog.exportKeyCommands" : "fileDialog.importKeyCommands");
					dialog.filters = {fileFilter("fileDialog.keyCommandFiles", "json")};
					dialog.parent = window.id();
					m_shell.showFileDialog(dialog,
						[this, exporting, id = window.id(), title = dialog.title,
							titleId = exporting ? "notices.exportKeyCommands" : "notices.importKeyCommands"](
							const ui::FileDialogResult& result)
						{
							if (!result.error.empty())
								logging::warning("The file dialog failed: {}", result.error);
							if (result.files.empty())
								return;
							const std::filesystem::path& file = result.files.front();
							const auto finished = [this, id, title, titleId](const engine::Result& done)
							{
								// A command that worked takes the message of an earlier failure away.
								showKeyCommandsError(id, title, titleId, done.ok() ? std::string() : done.error);
							};
							if (exporting)
								m_binding.send("keyCommands.export", {{"path", file.u8string()}}, finished);
							else
								m_binding.send("keyCommands.import",
									{{"path", file.u8string()}, {"name", file.stem().u8string()}}, finished);
						});
				}});
		// File > Export > Key Command Assignments (reference manual p. 1560): an HTML list of every key that runs a
		// command, which the user saves where they choose.
		m_keys.add({"keyCommands.exportAssignments",
			"Exports the list of every key command assignment as an HTML file that the user chooses.",
			[this](ui::Window& window, Rml::Element* /*zone*/)
			{
				ui::FileDialog dialog;
				dialog.kind = ui::FileDialogKind::Save;
				dialog.title = m_strings.text("fileDialog.exportKeyCommandAssignments");
				dialog.filters = {fileFilter("fileDialog.htmlFiles", "html")};
				dialog.parent = window.id();
				m_shell.showFileDialog(dialog,
					[this, id = window.id(), title = dialog.title](const ui::FileDialogResult& result)
					{
						if (!result.error.empty())
							logging::warning("The file dialog failed: {}", result.error);
						if (result.files.empty())
							return;
						std::filesystem::path file = result.files.front();
						if (file.extension().empty())
							file += ".html";
						try
						{
							files::writeAtomically(file, keyAssignmentsHtml(m_strings, m_keys.assignments()));
						}
						catch (const std::exception& error)
						{
							// The notice's title names the export; the message is the write's own error.
							showKeyCommandsError(id, title, "notices.exportKeyAssignments", error.what());
						}
					});
			}});
		// For the dialog: the commands with their default keys, and keys as the settings and the platform write them.
		m_lua.addFunction(
			"ui.keyCommands", [this](const engine::Json&) { return engine::Json{{"commands", m_keys.commands()}}; });
		m_lua.addFunction("ui.keyName",
			[](const engine::Json& parameters)
			{
				ui::KeyPress keys;
				try
				{
					if (const auto written = parameters.find("keys"); written != parameters.end())
					{
						keys = ui::parseKeys(written->get<std::string>());
					}
					else
					{
						keys.key = static_cast<Rml::Input::KeyIdentifier>(parameters.at("key").get<int>());
						for (const auto& [name, flag] :
							{std::pair<const char*, int>{"ctrl", Rml::Input::KM_CTRL}, {"alt", Rml::Input::KM_ALT},
								{"shift", Rml::Input::KM_SHIFT}, {"meta", Rml::Input::KM_META}})
							if (parameters.value(name, false))
								keys.modifiers |= flag;
					}
					// Keys that can't be written, such as a modifier on its own, are none.
					const std::string setting = ui::keySetting(keys);
					if (!(ui::parseKeys(setting) == keys) || keys.key == Rml::Input::KI_LMENU)
						return engine::Json::object();
					return engine::Json{{"keys", setting}, {"name", ui::keyName(keys)}};
				}
				catch (const std::invalid_argument&)
				{
					return engine::Json::object();
				}
			});
		// The user's key commands and macros, now and when they change.
		const auto setting = [this](const char* key)
		{
			const engine::Result result = engine::Client(m_engine).call("settings.get", {{"key", key}});
			return result.ok() ? result.value.at("value") : engine::Json::array();
		};
		m_keySettings = {{"ui.keyCommands", setting("ui.keyCommands")}, {"ui.macros", setting("ui.macros")}};
		applyKeySettings();
		m_keySettingsChanged.push_back(m_binding.on("settings.changed",
			[this](const engine::Event& event)
			{
				const engine::Json& values = event.data.at("values");
				bool changed = false;
				for (const char* key : {"ui.keyCommands", "ui.macros"})
					if (const auto value = values.find(key); value != values.end())
					{
						m_keySettings[key] = *value;
						changed = true;
					}
				if (changed)
					applyKeySettings();
			}));
		// The mixer snapshots' recall settings (reference manual pp. 453-454), which every mixer shares: the user
		// setting mixer.snapshotRecall, so they last across projects and restarts.
		if (const engine::Result recallSettings =
				engine::Client(m_engine).call("settings.get", {{"key", "mixer.snapshotRecall"}});
			recallSettings.ok())
			*m_snapshotRecall = recallSettings.value.at("value");
		// Sync Selection in Project Window and Mixer and Track Selection Follows Event Selection (reference manual
		// pp. 1596, 1600), and 'Edit Solo'/'Record in MIDI Editors' Follow Focus (p. 1595), now and when they change.
		const auto selectionSettings = [this](const engine::Json& values)
		{
			if (const auto value = values.find("ui.syncSelection"); value != values.end() && value->is_boolean())
			{
				m_syncSelection = value->get<bool>();
				m_syncedTracks.reset(); // turned on, the mixers take the track selection at once
			}
			if (const auto value = values.find("ui.trackSelectionFollowsEvents");
				value != values.end() && value->is_boolean())
				m_trackSelectionFollowsEvents = value->get<bool>();
			if (const auto value = values.find("editing.soloRecordFollowFocus");
				value != values.end() && value->is_boolean())
				m_soloRecordFollowFocus = value->get<bool>();
		};
		selectionSettings({{"ui.syncSelection", setting("ui.syncSelection")},
			{"ui.trackSelectionFollowsEvents", setting("ui.trackSelectionFollowsEvents")},
			{"editing.soloRecordFollowFocus", setting("editing.soloRecordFollowFocus")}});
		m_selectionSettingsChanged.push_back(m_binding.on("settings.changed",
			[selectionSettings](const engine::Event& event) { selectionSettings(event.data.at("values")); }));
		m_snapshotRecallChanged.push_back(m_binding.on("settings.changed",
			[this](const engine::Event& event)
			{
				const engine::Json& values = event.data.at("values");
				if (const auto value = values.find("mixer.snapshotRecall"); value != values.end())
					*m_snapshotRecall = *value;
				// Whether the selected tracks are record-enabled changes with these at once.
				if (values.contains("editing.recordSelectedMidi") || values.contains("editing.recordSelectedAudio"))
					m_recordFocus.reset();
			}));
	}

	void AppUi::applyKeySettings()
	{
		m_keys.customize(m_keySettings.at("ui.keyCommands"), m_keySettings.at("ui.macros"));
		// Edit > Macros: the macros, and Key Commands to set them up.
		auto* document = dynamic_cast<Rml::ElementDocument*>(m_menuDocument.get());
		Rml::Element* menu = document != nullptr ? document->GetElementById("macros-menu") : nullptr;
		if (menu == nullptr)
			return;
		std::string items;
		for (const engine::Json& macro : m_keySettings.at("ui.macros"))
		{
			const std::string name = macro.value("name", std::string());
			items += "<menuitem command=\"macro." + Rml::StringUtilities::EncodeRml(name) + R"(" data-i18n-user="">)" +
				Rml::StringUtilities::EncodeRml(name) + "</menuitem>";
		}
		if (!items.empty())
			items += "<menuseparator/>";
		menu->SetInnerRML(items + "<menuitem command=\"window.keyCommands\">" +
			Rml::StringUtilities::EncodeRml(m_strings.text("menu.edit.keyCommands")) + "</menuitem>");
		// Edit > Scripts: the user scripts, and the script console (docs/features/scripts.md).
		if (Rml::Element* scripts = document->GetElementById("scripts-menu"))
		{
			items.clear();
			for (const auto& [name, file] : m_scripts)
				items += "<menuitem command=\"script." + Rml::StringUtilities::EncodeRml(name) +
					R"(" data-i18n-user="">)" + Rml::StringUtilities::EncodeRml(name) + "</menuitem>";
			if (!items.empty())
				items += "<menuseparator/>";
			scripts->SetInnerRML(items + "<menuitem command=\"window.scriptConsole\">" +
				Rml::StringUtilities::EncodeRml(m_strings.text("menu.edit.scriptConsole")) + "</menuitem>");
		}
		m_menu.reset(); // its items are gone
		m_menu = std::make_unique<ui::MainMenu>(m_keys, m_main, *document, m_barWindow);
	}

	void AppUi::recallSnapshot(ui::Window& window, engine::Json parameters)
	{
		if (!m_snapshotRecall->value("warnBeforeDeletingPluginAutomation", true))
		{
			m_binding.send("mixer.recallSnapshot", std::move(parameters));
			return;
		}
		// Warn Before Deleting Plug-in Automation (p. 454): asks while the automation is still there, before the
		// recall.
		engine::Json query = {{"snapshot", parameters.at("snapshot")}};
		if (const auto channels = parameters.find("channels"); channels != parameters.end())
			query["channels"] = *channels;
		m_binding.send("mixer.snapshotAutomation", std::move(query),
			[this, id = window.id(), parameters = std::move(parameters)](const engine::Result& result)
			{
				// A refused query (no such snapshot) lets the recall say what is wrong.
				if (!result.ok() || result.value.at("automation").empty())
				{
					m_binding.send("mixer.recallSnapshot", parameters);
					return;
				}
				auto* open = dynamic_cast<Rml::ElementDocument*>(m_snapshotWarning.get());
				if (open != nullptr && open->GetParentNode() != nullptr)
					return; // one warning at a time; it is modal
				ui::Window* found = m_shell.find(id);
				Rml::ElementDocument& dialog =
					openDialog(found != nullptr ? *found : m_main, "mixer-snapshot-warning.rml");
				m_snapshotWarning = dialog.GetObserverPtr();
				// The warning is resources/ui/mixer-snapshot-warning.rml (reference manual p. 454).
				m_snapshotWarningListener = std::make_unique<DialogAnswer>(
					dialog, "recall", [this, parameters] { m_binding.send("mixer.recallSnapshot", parameters); });
			});
	}

	void AppUi::showPluginFailed(const engine::Json& failure)
	{
		const uint64_t instance = failure.value("instance", uint64_t{0});
		std::string name = failure.value("name", std::string());
		if (name.empty())
			name = failure.value("plugin", std::string());
		const std::string reason = failure.value("reason", std::string());
		const bool blocklisted = failure.value("blocklisted", false);
		// One notice at a time: failures that arrive while it is open collect in it, so Reload offers every plugin of
		// a process that crashed or hung with them. Only a failure after it was closed starts a new list.
		auto* dialog = dynamic_cast<Rml::ElementDocument*>(m_pluginFailed.get());
		if (dialog == nullptr || dialog->GetParentNode() == nullptr)
		{
			m_pluginFailures.clear();
			Rml::ElementDocument& opened = openDialog(m_main, "plugin-failed.rml");
			m_pluginFailed = opened.GetObserverPtr();
			m_pluginFailedListener = std::make_unique<PluginFailedNotice>(opened, [this] { reloadFailedPlugins(); });
		}
		const auto found = std::find_if(m_pluginFailures.begin(), m_pluginFailures.end(),
			[instance](const PluginFailureNoticeEntry& entry) { return entry.instance == instance; });
		if (found != m_pluginFailures.end())
			*found = {instance, name, reason, blocklisted, {}};
		else
			m_pluginFailures.push_back({instance, name, reason, blocklisted, {}});
		updatePluginFailedNotice();
	}

	void AppUi::updatePluginFailedNotice()
	{
		auto* dialog = dynamic_cast<Rml::ElementDocument*>(m_pluginFailed.get());
		if (dialog == nullptr || dialog->GetParentNode() == nullptr)
			return;
		std::string html;
		bool reloadable = false;
		for (const PluginFailureNoticeEntry& entry : m_pluginFailures)
		{
			const std::string reasonText = m_strings.text(std::string("plugin.reason.") + entry.reason);
			html += Rml::StringUtilities::EncodeRml(
				m_strings.text(entry.blocklisted ? "plugin.failedBlocked" : "plugin.failedMessage",
					{{"name", entry.name}, {"reason", reasonText}}));
			html += "<br/>";
			if (entry.blocklisted)
				continue;
			reloadable = true;
			if (!entry.error.empty())
			{
				html += Rml::StringUtilities::EncodeRml(
					m_strings.text("plugin.reloadFailed", {{"name", entry.name}, {"error", entry.error}}));
				html += "<br/>";
			}
		}
		if (Rml::Element* message = dialog->GetElementById("plugin-failed-message"))
			message->SetInnerRML(html);
		if (Rml::Element* reload = dialog->GetElementById("plugin-failed-reload"))
		{
			if (reloadable)
				reload->RemoveAttribute("disabled");
			else
				reload->SetAttribute("disabled", "");
		}
	}

	void AppUi::showPluginProblems()
	{
		if (m_pluginsTried || !m_pluginProblems.settled())
			return;
		m_pluginsTried = true;
		if (m_pluginProblems.plugins().empty())
			return;
		// A line for each plugin and reason, with the tracks and output busses that use it, each once.
		struct Line
		{
			const engine::Json* problem = nullptr;
			std::set<uint64_t> channels;
			std::string names;
		};
		std::vector<Line> lines;
		for (const engine::Json& problem : m_pluginProblems.plugins())
		{
			const auto channel = problem.at("channel").get<uint64_t>();
			const auto name = problem.at("trackName").get<std::string>();
			const auto same = std::find_if(lines.begin(), lines.end(),
				[&problem](const auto& line)
				{
					return line.problem->at("plugin") == problem.at("plugin") &&
						line.problem->at("reason") == problem.at("reason") &&
						line.problem->at("error") == problem.at("error");
				});
			if (same == lines.end())
				lines.push_back({&problem, {channel}, name});
			else if (same->channels.insert(channel).second)
				same->names += ", " + name;
		}
		std::string message = m_strings.text("plugin.notLoaded.intro");
		for (const Line& line : lines)
			message += "\n" +
				m_strings.text("plugin.notLoaded.line",
					{{"name", line.problem->at("name").get<std::string>()}, {"tracks", line.names},
						{"reason", m_pluginProblems.reason(*line.problem)}});
		m_files.showNotice(m_main.id(), "notices.pluginsNotLoaded", message);
	}

	void AppUi::reloadFailedPlugins()
	{
		// The button stays down until every reload is answered, so a click can't queue one twice.
		if (Rml::Element* dialog = m_pluginFailed.get())
		{
			if (Rml::Element* reload = dialog->GetElementById("plugin-failed-reload"))
				reload->SetAttribute("disabled", "");
		}
		std::vector<uint64_t> instances;
		for (PluginFailureNoticeEntry& entry : m_pluginFailures)
		{
			if (entry.blocklisted)
				continue;
			entry.error.clear();
			instances.push_back(entry.instance);
		}
		for (const uint64_t instance : instances)
			m_binding.send("pluginhost.reload", {{"instance", instance}},
				[this, instance](const engine::Result& result)
				{
					// An instance that is gone, such as that of an extension's editor, has nothing left to reload.
					if (!result.ok())
						pluginReloaded({{"instance", instance}, {"error", result.error}},
							result.error == "no plugin instance " + std::to_string(instance));
				});
	}

	void AppUi::pluginReloaded(const engine::Json& recovery, bool recovered)
	{
		const uint64_t instance = recovery.value("instance", uint64_t{0});
		const auto found = std::find_if(m_pluginFailures.begin(), m_pluginFailures.end(),
			[instance](const PluginFailureNoticeEntry& entry) { return entry.instance == instance; });
		if (found == m_pluginFailures.end())
			return;
		auto* dialog = dynamic_cast<Rml::ElementDocument*>(m_pluginFailed.get());
		const bool open = dialog != nullptr && dialog->GetParentNode() != nullptr;
		if (recovered)
		{
			m_pluginFailures.erase(found);
			if (m_pluginFailures.empty())
			{
				if (open)
					dialog->Close();
				return;
			}
			if (open)
				updatePluginFailedNotice();
			return;
		}
		found->error = recovery.value("error", "");
		// A failed reload must show its error, even if the notice was closed meanwhile.
		if (!open)
		{
			Rml::ElementDocument& reopened = openDialog(m_main, "plugin-failed.rml");
			m_pluginFailed = reopened.GetObserverPtr();
			m_pluginFailedListener = std::make_unique<PluginFailedNotice>(reopened, [this] { reloadFailedPlugins(); });
		}
		updatePluginFailedNotice();
	}

	std::unique_ptr<ui::TransportControls> AppUi::transportControls(Rml::Element& root, ui::Window& window, bool fill)
	{
		if (fill)
			root.SetInnerRML(readText(m_resources / "ui" / "transport.rml"));
		ui::localize(root, m_strings);
		// The dividers only count where sections go for lack of room, the transport bar (reference manual p. 307);
		// the transport panel takes its sections' width and has none.
		if (fill && !root.HasAttribute("fit"))
			for (int i = root.GetNumChildren() - 1; i >= 0; --i)
				if (root.GetChild(i)->HasAttribute("divider"))
					root.RemoveChild(root.GetChild(i));
		const ui::WindowId id = window.id();
		auto controls = std::make_unique<ui::TransportControls>(
			m_engine, m_binding, m_strings, root,
			[this, id](const std::string& command, const engine::Json& parameters)
			{
				if (ui::Window* found = m_shell.find(id))
					m_keys.run(command, parameters, *found, nullptr);
			},
			[this](const std::string& command) { m_keys.release(command); },
			[this](const std::string& command, const engine::Json& parameters) { m_keys.check(command, parameters); });
		// A button held goes on until it is released; a click, a menu item or a script runs a command once.
		controls->holdWith(
			[this, id](const std::string& command, const engine::Json& parameters)
			{
				if (ui::Window* found = m_shell.find(id))
					m_keys.start(command, parameters, *found, nullptr);
			});
		controls->followSelection(
			[this] { return m_eventDisplay ? m_eventDisplay->selectionStart() : std::optional<int64_t>(); });
		return controls;
	}

	void AppUi::toggle(TransportWindow& shown, const char* name, const char* file, const char* titleId, ui::Size size)
	{
		if (const ui::Window* window = shown.shown(m_shell))
		{
			m_docking.saveWindows(); // its bounds as the user left them
			shown.controls.reset();
			m_shell.close(window->id());
			shown.window = 0;
			return;
		}
		shown.controls.reset(); // its window was closed
		ui::WindowSpec spec;
		spec.title = m_strings.text(titleId);
		spec.size = size;
		spec.bounds = m_docking.bounds(name);
		spec.hidden = m_hidden;
		ui::Window& window = m_shell.open(spec);
		const std::filesystem::path path = m_resources / "ui" / file;
		Rml::ElementDocument* document = window.context().LoadDocument(path.generic_u8string());
		Rml::Element* controls = document != nullptr ? document->GetElementById("transport") : nullptr;
		if (document == nullptr)
		{
			m_shell.close(window.id());
			logging::error("Cannot load {}", path.u8string());
			return;
		}
		document->Show();
		const bool panel = controls != nullptr;
		if (!fillTransport(shown, window, *document))
		{
			m_shell.close(window.id());
			shown.window = 0;
			return;
		}
		// Live reload loads the document again: the controls are made again in the new one.
		ui::ReloadHook& hook = hookReload(
			*document,
			[this, &shown, id = window.id()](Rml::ElementDocument& loaded)
			{
				shown.controls.reset();
				if (ui::Window* found = m_shell.find(id))
					fillTransport(shown, *found, loaded);
			},
			panel ? ui::ReloadHook::Fill(
						[this, &shown, id = window.id()](Rml::ElementDocument& loaded)
						{
							ui::Window* found = m_shell.find(id);
							Rml::Element* sections = loaded.GetElementById("transport");
							if (found != nullptr && sections != nullptr && shown.controls)
								fitTransportPanel(shown, *found, *sections, false);
						})
				  : ui::ReloadHook::Fill());
		if (panel)
		{
			m_docking.attach(name, *document);
			hook.afterAttach();
			fitTransportPanel(shown, window, *controls, !spec.bounds);
		}
	}

	// The transport panel's #transport gets the controls, a docking window for its sections; the time display window
	// has its own, at the size it was given. Controls with a command that doesn't exist or parameters it doesn't take
	// (#446) make the window close, as a document that doesn't load does.
	bool AppUi::fillTransport(TransportWindow& shown, ui::Window& window, Rml::ElementDocument& document)
	{
		Rml::Element* controls = document.GetElementById("transport");
		Rml::Element& root = controls != nullptr ? *controls : document;
		try
		{
			shown.controls = transportControls(root, window, controls != nullptr);
		}
		catch (const std::invalid_argument& error)
		{
			logging::error("Cannot show {}: {}", document.GetSourceURL(), error.what());
			return false;
		}
		shown.window = window.id();
		if (controls == nullptr)
			shown.controls->onSize(
				[this, id = window.id()](int size)
				{
					const ui::Window* found = m_shell.find(id);
					if (found == nullptr)
						return;
					ui::Rect bounds = m_shell.bounds(id);
					const ui::Size sized = timeDisplaySize(m_shell, *found, size, found->dpRatio());
					if (bounds.size() == sized)
						return;
					bounds.width = sized.width;
					bounds.height = sized.height;
					m_shell.setBounds(id, bounds);
				});
		return true;
	}

	void AppUi::fitTransportPanel(TransportWindow& shown, ui::Window& window, Rml::Element& sections, bool centre)
	{
		// Once the controls show the project, their displays grow with their text, and the panel follows (#1474,
		// #1527, #1612).
		m_panelFit.open(window, sections, centre);
		shown.controls->onShown([this] { m_panelFit.follow(); });
	}

	ui::ReloadHook& AppUi::hookReload(
		Rml::ElementDocument& document, ui::ReloadHook::Fill before, ui::ReloadHook::Fill after)
	{
		m_reloadHooks.erase(std::remove_if(m_reloadHooks.begin(), m_reloadHooks.end(),
								[](const std::unique_ptr<ui::ReloadHook>& hook) { return !hook->alive(); }),
			m_reloadHooks.end());
		return *m_reloadHooks.emplace_back(
			std::make_unique<ui::ReloadHook>(document, std::move(before), std::move(after)));
	}

	void AppUi::toggleTransportPanel()
	{
		toggle(m_transportPanel, "transportPanel", "transport-panel.rml", "transport.window", g_transportPanelSize);
		m_docking.saveWindows();
	}

	void AppUi::toggleMaxRecordTime()
	{
		m_docking.saveWindows(); // its bounds as the user left them
		if (m_shell.find(m_maxRecordTimeWindow) != nullptr)
		{
			m_shell.close(m_maxRecordTimeWindow);
			m_maxRecordTime.reset();
			return;
		}
		ui::WindowSpec spec;
		spec.title = m_strings.text("maxRecordTime.title");
		spec.size = {260, 60};
		spec.bounds = m_docking.bounds("maxRecordTime");
		spec.hidden = m_hidden;
		const ui::Window& window = m_shell.open(spec);
		m_maxRecordTimeWindow = window.id();
		const std::filesystem::path file = m_resources / "ui" / "max-record-time.rml";
		Rml::ElementDocument* document = window.context().LoadDocument(file.generic_u8string());
		if (document == nullptr)
		{
			m_shell.close(m_maxRecordTimeWindow);
			logging::error("Cannot load {}", file.u8string());
			return;
		}
		document->Show();
		m_maxRecordTime = std::make_unique<ui::StatusLine>(m_binding, m_strings, *document);
		m_docking.saveWindows();
	}

	// The time display window grows and shrinks with the UI scale, as its digits do (#566): a window at the size of one
	// of its presets stays at that one, one the user sized keeps its proportions. ui.layout keeps the UI scale with its
	// bounds, so that a window closed meanwhile, also before a restart or in a workspace, opens scaled from the one it
	// was saved at (#2143).
	void AppUi::scaleTimeDisplay(float before, float after)
	{
		if (!(before > 0.0F))
			return;
		if (const ui::Window* window = timeDisplay(); window != nullptr && m_timeDisplay.controls)
		{
			scaleTimeDisplayBounds(*window, m_timeDisplay.controls->size(), after / before);
			m_docking.setBoundsScale("timeDisplay", after);
		}
	}

	// Another client's ui.layout, such as a workspace's, gave the open window bounds saved at another UI scale.
	void AppUi::placeTimeDisplay()
	{
		const ui::Window* window = timeDisplay();
		if (window == nullptr || !m_timeDisplay.controls)
			return;
		const float scale = m_shell.uiScale();
		scaleTimeDisplayBounds(
			*window, m_timeDisplay.controls->size(), scale / m_docking.boundsScale("timeDisplay").value_or(scale));
		m_docking.setBoundsScale("timeDisplay", scale);
	}

	void AppUi::scaleTimeDisplayBounds(const ui::Window& window, int size, float factor)
	{
		ui::Rect bounds = m_shell.bounds(window.id());
		ui::Size sized = timeDisplaySize(m_shell, window, size, window.dpRatio());
		if (!(bounds.size() == timeDisplaySize(m_shell, window, size, window.dpRatio() / factor)))
			sized = {static_cast<int>(std::lround(static_cast<float>(bounds.width) * factor)),
				static_cast<int>(std::lround(static_cast<float>(bounds.height) * factor))};
		if (sized == bounds.size())
			return;
		bounds.width = sized.width;
		bounds.height = sized.height;
		m_shell.setBounds(window.id(), bounds);
	}

	void AppUi::toggleTimeDisplay()
	{
		// A new window opens at the saved size rather than at the default size and jumping when ui.timeDisplay is read;
		// one the user sized has its bounds, at the UI scale they have now (#566).
		const bool opens = timeDisplay() == nullptr;
		const bool saved = m_docking.bounds("timeDisplay").has_value();
		int size = 1;
		if (opens)
		{
			const engine::Result options = engine::Client(m_engine).call("settings.get", {{"key", "ui.timeDisplay"}});
			const engine::Json value = options.ok() ? options.value.at("value") : engine::Json::object();
			if (const auto found = value.find("size");
				value.is_object() && found != value.end() && found->is_number_integer())
				size = std::clamp(found->get<int>(), 0, 4);
		}
		toggle(m_timeDisplay, "timeDisplay", "time-display.rml", "timeDisplay.window",
			g_timeDisplaySizes.at(static_cast<size_t>(size)));
		if (const ui::Window* window = timeDisplay(); opens && window != nullptr)
		{
			if (saved)
			{
				const float scale = m_shell.uiScale();
				scaleTimeDisplayBounds(*window, size, scale / m_docking.boundsScale("timeDisplay").value_or(scale));
			}
			else if (ui::Rect bounds = m_shell.bounds(window->id());
				!(bounds.size() == timeDisplaySize(m_shell, *window, size, window->dpRatio())))
			{
				// It keeps its size on a monitor whose usable area the shell shrank it to.
				bounds.width = timeDisplaySize(m_shell, *window, size, window->dpRatio()).width;
				bounds.height = timeDisplaySize(m_shell, *window, size, window->dpRatio()).height;
				m_shell.setBounds(window->id(), bounds);
			}
			m_docking.setBoundsScale("timeDisplay", m_shell.uiScale());
		}
		m_docking.saveWindows();
	}

	void AppUi::enter(const std::string& field)
	{
		// While the transport bar floats in a window of its own (#1322), its docked element is hidden and the
		// floating one is edited instead.
		if (const std::shared_ptr<ui::TransportControls> floating = m_floatingTransportBar.lock())
			if (floating->edit(field))
				return;
		if (m_transportBar && m_transportBar->edit(field))
			return;
		if (transportPanel() == nullptr)
			toggleTransportPanel();
		if (m_transportPanel.controls)
			m_transportPanel.controls->edit(field);
	}

	void AppUi::deselectLanes(const ui::GlobalEventLane* except)
	{
		for (ui::GlobalEventLane* lane : {m_arrangerLane.get(), m_chordLane.get(), m_scaleLane.get()})
			if (lane != nullptr && lane != except)
				lane->deselect();
	}

	std::vector<uint64_t> AppUi::selectedChordEvents() const
	{
		for (const ui::GlobalEventLane* lane : {m_chordLane.get(), m_scaleLane.get()})
			if (lane != nullptr && !lane->selection().empty())
				return lane->selection();
		return {};
	}

	void AppUi::deselectTempoEvents()
	{
		if (m_tempoLane && !m_tempoLane->curve().selection().empty())
			m_tempoLane->curve().setSelection({});
	}

	void AppUi::releaseProject()
	{
		m_markerLines.reset();
		m_tempoLane.reset();
		m_signatureLane.reset();
		m_transposeLane.reset();
		m_chordLane.reset();
		m_scaleLane.reset();
		m_arrangerLane.reset();
		m_rulerLanes.reset();
		m_inPlace.reset();
		m_colorMenu.reset();
		m_trackList.reset();
		m_infoLine.reset();
		if (const std::shared_ptr<FloatingInfoLine> floating = m_floatingInfoLine.lock())
			floating->line.reset(); // before the event display it shows goes
		m_toolbarQuantize.reset();
		m_statusLine.reset();
		m_workspacesMenu.reset();
		m_recentProjectsMenu.reset();
		m_extensionsMenus.clear();
		m_menu.reset();
		m_eventDisplay.reset();
		m_transportBar.reset();
	}

	void AppUi::prepareProject(Rml::ElementDocument& document)
	{
		// The transport bar's sections are there when the docking system reads them.
		if (Rml::Element* bar = document.GetElementById("transport-bar"))
			m_transportBar = transportControls(*bar, m_main, true);
		// Before the docking system fills the Visibility tab with it.
		m_trackVisibility = std::make_unique<ui::TrackVisibility>(m_binding, document, m_strings);
	}

	ui::EventDisplay& AppUi::showProject()
	{
		const std::filesystem::path file = m_resources / "ui" / "project.rml";
		Rml::ElementDocument* document = m_main.context().LoadDocument(file.generic_u8string());
		if (document == nullptr || document->GetElementById("event-display") == nullptr)
		{
			if (document != nullptr)
				document->Close();
			throw std::runtime_error("cannot load the project window from " + file.u8string());
		}
		document->Show();
		releaseProject();
		prepareProject(*document);
		// Live reload (Debug builds) loads the document again: the app lets go of what filled the old one, the
		// docking system attaches the new one, and the app fills that (docs/features/docking.md).
		m_projectReload = std::make_unique<ui::ReloadHook>(
			*document,
			[this](Rml::ElementDocument& loaded)
			{
				releaseProject();
				prepareProject(loaded);
			},
			[this](Rml::ElementDocument& loaded) { fillProject(loaded); });
		m_docking.attach("project", *document);
		m_projectReload->afterAttach();
		ui::EventDisplay& display = fillProject(*document);
		// A profile switch that GNUbase couldn't finish nor undo at the start: the Profile Manager tells the user
		// (docs/features/profiles.md).
		m_binding.send("profile.list", engine::Json::object(),
			[this](const engine::Result& result)
			{
				if (result.ok() && result.value.value("unfinished", false))
					m_keys.run("window.profiles", engine::Json::object(), m_main, nullptr);
			});
		return display;
	}

	ui::EventDisplay& AppUi::fillProject(Rml::ElementDocument& document)
	{
		Rml::Element* root = document.GetElementById("event-display");
		if (root == nullptr)
			throw std::runtime_error("the project window has no #event-display");
		m_eventDisplay = std::make_unique<ui::EventDisplay>(m_engine, m_binding, m_projectReads, m_strings, *root);
		m_eventDisplay->onViewChanged([this] { followLinkedCursors(); });
		// Imports into the project window that the engine refuses say why, as the project file commands do (#1976).
		m_eventDisplay->onImportFailed([this](const std::string& error) { m_files.showError(m_main.id(), error); });
		// A double click on a part opens it where the preference says (p. 1603).
		m_eventDisplay->onOpenEditor(
			[this](const std::vector<uint64_t>& parts) { openEditor(doubleClickEditor(), parts); });
		m_eventDisplay->onOpenSampleEditor([this](uint64_t event) { openSampleEditor(event); });
		m_eventDisplay->onLeftExtension([this](std::vector<uint64_t> events) { leftExtension(std::move(events)); });
		// An audio event dragged onto the sampler panel loads into its sampler track (p. 710).
		const auto isAudioEvent = [this](uint64_t event)
		{
			const engine::Json& project = m_eventDisplay->project();
			if (!project.is_object())
				return false;
			const engine::Json events = project.value("audioEvents", engine::Json::array());
			return std::any_of(events.begin(), events.end(),
				[event](const engine::Json& each) { return each.value("id", uint64_t{0}) == event; });
		};
		m_eventDisplay->onDropEvent(
			[this, isAudioEvent](uint64_t event, Rml::Element& target)
			{
				const std::shared_ptr<ui::SamplerPanel> panel = m_sampler.lock();
				return panel && isAudioEvent(event) && panel->dropEvent(event, target);
			});
		m_eventDisplay->onDropEventElsewhere(
			[this](uint64_t event, float x, float y) { dropAudioEventElsewhere(event, x, y); });
		// Paste goes onto the selected track (reference manual p. 270).
		m_eventDisplay->useTrackSelection(
			[this] { return m_trackList ? m_trackList->selection() : std::vector<uint64_t>(); });
		// The quantize panel lists the tracks of the selected audio events with hitpoints (#1344).
		m_eventDisplay->onSelectionShown([this] { refreshHitpointTracks(); });
		if (Rml::Element* quantize = document.GetElementById("toolbar-quantize"))
			m_toolbarQuantize = std::make_unique<ui::QuantizePanel>(m_binding, m_strings, *quantize,
				ui::QuantizePanel::Layout::Toolbar,
				[this](const std::string& command) { m_keys.run(command, engine::Json::object(), m_main, nullptr); });
		m_statusLine = std::make_unique<ui::StatusLine>(m_binding, m_strings, document);
		if (Rml::Element* info = document.GetElementById("info-line"))
		{
			m_infoLine = std::make_unique<ui::InfoLine>(*m_eventDisplay, m_binding, m_strings, *info);
			m_infoLine->setExtension([this](const std::string& choice) { chooseEventExtension(choice); });
			m_docking.arrangeSections(*info); // its fields are the sections of its setup pane, there only now
		}
		if (Rml::Element* tracks = document.GetElementById("track-list"))
			m_trackList = std::make_unique<ui::TrackList>(*m_eventDisplay, m_binding, m_meters, m_strings, *tracks);
		// The visibility agents that pick tracks by the selection take the track list's (reference manual p. 456).
		if (m_trackVisibility)
			m_trackVisibility->setSelection(
				[this] { return m_trackList ? m_trackList->selection() : std::vector<uint64_t>(); });
		if (m_trackList)
			m_colorMenu = std::make_unique<ui::ColorMenu>([this] { return m_eventDisplay.get(); },
				[this] { return m_trackList.get(); }, m_binding, m_strings, document);
		// The color tool's color on its button and its Choose Event Color pane (reference manual pp. 114-115).
		m_eventDisplay->onToolColor(
			[this]
			{
				if (m_colorMenu)
					m_colorMenu->showToolColor();
				if (const std::shared_ptr<FloatingToolbar> floating = m_floatingToolbar.lock();
					floating && floating->colorMenu)
					floating->colorMenu->showToolColor();
			});
		m_eventDisplay->onChooseColor(
			[this](float x, float y)
			{
				if (m_colorMenu)
					m_colorMenu->openAt(x, y);
			});
		m_menuDocument = document.GetObserverPtr();
		m_menu = std::make_unique<ui::MainMenu>(m_keys, m_main, document, m_barWindow);
		applyKeySettings(); // Edit > Macros
		if (Rml::Element* workspaces = document.GetElementById("workspaces-menu"))
			m_workspacesMenu = std::make_unique<ui::WorkspacesMenu>(m_binding, m_strings, *workspaces);
		if (Rml::Element* recent = document.GetElementById("recent-projects-menu"))
			m_recentProjectsMenu = std::make_unique<ui::RecentProjectsMenu>(
				m_binding, *recent, [this](const std::string& file) { m_files.openFile(m_main, file); });
		for (const char* menu : {"extensions-menu", "event-extensions-menu"})
			if (Rml::Element* extensions = document.GetElementById(menu))
				m_extensionsMenus.push_back(std::make_unique<ui::ExtensionsMenu>(m_binding, m_strings, *extensions,
					[this](const std::string& plugin)
					{ changeExtensions(m_main, processTarget(m_main, nullptr), plugin); }));
		m_markerLines = std::make_unique<ui::MarkerLines>(*m_eventDisplay, m_binding, m_projectReads);
		m_tempoLane = std::make_unique<ui::TempoLane>(*m_eventDisplay, m_binding);
		m_signatureLane = std::make_unique<ui::SignatureLane>(*m_eventDisplay, m_binding, m_strings);
		m_transposeLane = std::make_unique<ui::GlobalEventLane>(*m_eventDisplay, m_binding);
		m_chordLane = std::make_unique<ui::GlobalEventLane>(*m_eventDisplay, m_binding, ui::LaneKind::Chord);
		m_scaleLane = std::make_unique<ui::GlobalEventLane>(*m_eventDisplay, m_binding, ui::LaneKind::Scale);
		m_arrangerLane = std::make_unique<ui::GlobalEventLane>(*m_eventDisplay, m_binding, ui::LaneKind::Arranger);
		m_arrangerLane->onDropElsewhere(
			[this](const std::string& events, float x, float y) { return dropArrangerEvents(events, x, y); });
		m_rulerLanes = std::make_unique<ui::RulerLanes>(*m_eventDisplay);
		m_inPlace = std::make_unique<ui::InPlaceEditors>(
			*m_eventDisplay, m_binding, m_strings, [this] { return m_trackList.get(); },
			[this] { return m_engine.playbackPosition(); });
		fillFloatingToolbar();
		fillFloatingInfoLine();
		if (m_infoLine)
		{
			m_infoLine->followMarkers(
				[this] { return m_markerLines != nullptr ? m_markerLines->selection() : std::vector<uint64_t>(); });
			m_infoLine->followArranger(
				[this] { return m_arrangerLane != nullptr ? m_arrangerLane->selection() : std::vector<uint64_t>(); });
			m_infoLine->followChords([this] { return selectedChordEvents(); });
			m_infoLine->followSignatures([this]
				{ return m_signatureLane != nullptr ? m_signatureLane->row().selection() : std::vector<int64_t>(); });
		}
		const auto deselectPoints = [this]
		{
			if (m_eventDisplay && m_eventDisplay->automationSelected())
				m_eventDisplay->deselectAutomation();
		};
		m_markerLines->onSelect(
			[this, deselectPoints](const std::vector<uint64_t>& selection)
			{
				if (ui::MarkersWindow* window = markers(); window != nullptr && window->syncsSelection())
					window->setSelection(selection);
				// Markers selected deselect the time signature events, the arranger events and the automation points:
				// Delete deletes what was selected last.
				if (selection.empty())
					return;
				deselectTempoEvents();
				if (m_signatureLane)
					m_signatureLane->row().setSelection({});
				deselectLanes();
				deselectPoints();
			});
		// So do time signature events selected: the markers, the arranger events, the automation points and the
		// selection range go.
		m_signatureLane->onSelect(
			[this, deselectPoints]
			{
				deselectTempoEvents();
				if (m_markerLines)
					m_markerLines->deselect();
				deselectLanes();
				deselectPoints();
				if (m_eventDisplay && m_eventDisplay->range())
					m_eventDisplay->setRange(std::nullopt);
			});
		// And tempo events selected on their lane: everything else goes (#2859).
		m_tempoLane->curve().onRefusal(
			[this](const std::string& error)
			{
				if (m_eventDisplay)
					m_eventDisplay->showRefusal(error);
			});
		m_tempoLane->curve().onSelect(
			[this, deselectPoints]
			{
				if (m_tempoLane->curve().selection().empty())
					return;
				if (m_markerLines)
					m_markerLines->deselect();
				deselectLanes();
				if (m_signatureLane)
					m_signatureLane->row().setSelection({});
				deselectPoints();
				if (m_eventDisplay)
				{
					m_eventDisplay->select({});
					if (m_eventDisplay->range())
						m_eventDisplay->setRange(std::nullopt);
				}
			});
		// And arranger, chord and scale events selected on their lanes: the events and the time signature events too
		// (#2076, #3372).
		for (ui::GlobalEventLane* lane : {m_arrangerLane.get(), m_chordLane.get(), m_scaleLane.get()})
			lane->onSelect(
				[this, lane, deselectPoints]
				{
					deselectLanes(lane);
					deselectTempoEvents();
					if (m_markerLines)
						m_markerLines->deselect();
					if (m_signatureLane)
						m_signatureLane->row().setSelection({});
					if (m_eventDisplay)
					{
						m_eventDisplay->select({});
						if (m_eventDisplay->range())
							m_eventDisplay->setRange(std::nullopt);
					}
					deselectPoints();
				});
		if (m_trackList)
		{
			m_trackList->onSelected(
				[this]
				{
					m_syncedTracks.reset();
					m_followEvents = false;
					m_eventSelectionsMade = m_eventDisplay->selectionsMade();
					// The Mackie Control surfaces' SELECT LEDs follow the project window's selection (#194).
					const std::vector<uint64_t> tracks = m_trackList->selection();
					m_binding.send("mackieControl.select",
						{{"track", tracks.empty() ? engine::Json(nullptr) : engine::Json(tracks.front())}});
				});
			m_trackList->onArrangerEditor([this] { m_shell.post([this] { openArranger(); }); });
			m_trackList->onEditInstrument(
				[this](uint64_t channel) { m_shell.post([this, channel] { editInstrument(channel); }); });
			m_trackList->onClickPatternOption(
				[this](const std::string& option)
				{
					if (m_signatureLane)
						m_signatureLane->clickPatternOption(option);
				});
		}
		// The render dialog's File Path (reference manual p. 1473).
		if (m_trackList)
			m_trackList->onChooseFolder(
				[this](const std::string& title, std::function<void(const std::string&)> chosen)
				{
					ui::FileDialog dialog;
					dialog.kind = ui::FileDialogKind::Folder;
					dialog.title = title;
					dialog.parent = m_main.id();
					m_shell.showFileDialog(dialog,
						[chosen = std::move(chosen)](const ui::FileDialogResult& result)
						{
							if (!result.files.empty())
								chosen(result.files.front().u8string());
						});
				});
		// The marker tracks' Locate menus select the marker, Shift-click on Add Cycle Marker names the new one.
		if (m_trackList)
			m_trackList->onMarker(
				[this](uint64_t marker, bool rename)
				{
					if (m_markerLines == nullptr)
						return;
					m_markerLines->pick({marker});
					if (rename)
						m_markerLines->rename(marker);
				});
		return *m_eventDisplay;
	}

	ui::MarkersWindow* AppUi::toggleMarkers()
	{
		const bool open = m_markers != nullptr && m_shell.find(m_markersWindow) != nullptr;
		m_markers.reset();
		if (open)
		{
			m_shell.close(m_markersWindow);
			m_docking.saveWindows();
			return nullptr;
		}
		ui::WindowSpec spec;
		spec.title = m_strings.text("markers.title");
		spec.size = {800, 360};
		spec.bounds = m_docking.bounds("markers");
		spec.hidden = m_hidden;
		const ui::Window& window = m_shell.open(spec);
		m_markersWindow = window.id();
		const std::filesystem::path file = m_resources / "ui" / "markers.rml";
		Rml::ElementDocument* document = window.context().LoadDocument(file.generic_u8string());
		if (document == nullptr)
		{
			m_shell.close(m_markersWindow);
			throw std::runtime_error("cannot load the markers window from " + file.u8string());
		}
		document->Show();
		m_markers = std::make_unique<ui::MarkersWindow>(m_engine, m_binding, m_projectReads, m_strings, *document);
		// Sync Selection: the markers window's selection is the project window's.
		m_markers->onSelect(
			[this](const std::vector<uint64_t>& selection)
			{
				if (m_markerLines == nullptr || m_markers == nullptr || !m_markers->syncsSelection())
					return;
				m_markerLines->setSelection(selection);
				if (selection.empty() || m_eventDisplay == nullptr)
					return;
				// The project window selects events, markers, arranger or time signature events, as when a marker is
				// clicked in it (#606).
				if (!m_eventDisplay->selection().empty())
					m_eventDisplay->select({});
				deselectTempoEvents();
				deselectLanes();
				if (m_signatureLane)
					m_signatureLane->row().setSelection({});
				if (m_eventDisplay->automationSelected())
					m_eventDisplay->deselectAutomation(); // as the markers' onSelect does (#2011)
			});
		m_markers->syncFrom(
			[this] { return m_markerLines != nullptr ? m_markerLines->selection() : std::vector<uint64_t>(); });
		m_docking.saveWindows();
		return m_markers.get();
	}

	ui::MappingAssistant& AppUi::openMappingAssistant(const std::string& surface, const std::string& control)
	{
		std::string shown = surface;
		if (const std::shared_ptr<ui::MidiRemotePanel> panel = m_midiRemotePanel.lock(); panel && shown.empty())
			shown = panel->selectedSurface();
		if (m_mappingAssistant == nullptr || m_shell.find(m_mappingAssistantWindow) == nullptr)
		{
			m_mappingAssistant.reset();
			Rml::ElementDocument& document = openWindow(m_mappingAssistantWindow, "mappingAssistant",
				m_strings.text("mappingAssistant.title"), {1000, 640}, "mapping-assistant.rml");
			document.Show();
			m_mappingAssistant =
				std::make_unique<ui::MappingAssistant>(m_binding, m_projectReads, m_strings, m_keys, document);
			m_docking.saveWindows();
		}
		m_mappingAssistant->show(shown, control);
		m_shell.raise(m_mappingAssistantWindow);
		return *m_mappingAssistant;
	}

	void AppUi::openRemoteControlEditor(uint64_t slot)
	{
		ui::RemoteControlEditorWindow* editor = remoteControlEditor();
		if (editor == nullptr)
		{
			Rml::ElementDocument& document = openWindow(m_remoteControlEditorWindow, "remoteControlEditor",
				m_strings.text("remoteControlEditor.title"), {760, 480}, "remote-control-editor.rml");
			document.Show();
			m_remoteEditor =
				std::make_unique<ui::RemoteControlEditorWindow>(m_binding, m_strings, m_contextHelp, document);
			editor = m_remoteEditor.get();
			m_docking.saveWindows();
		}
		// The plug-in that the window shows, and the window in front of the others.
		editor->show(slot);
		m_shell.raise(m_remoteControlEditorWindow);
	}

	ui::VideoPlayer* AppUi::toggleVideoPlayer()
	{
		const bool open = m_videoPlayer != nullptr && m_shell.find(m_videoPlayerWindow) != nullptr;
		m_videoPlayer.reset();
		if (open)
		{
			m_videoSettingsChanged.reset();
			m_docking.saveWindows(); // its bounds as the user left them
			m_shell.close(m_videoPlayerWindow);
			m_docking.saveWindows(); // that it is closed
			m_videoPlayerSettings = engine::Json();
			return nullptr;
		}
		const bool savedBounds = m_docking.bounds("videoPlayer").has_value();
		Rml::ElementDocument& document = openWindow(
			m_videoPlayerWindow, "videoPlayer", m_strings.text("videoPlayer.title"), {640, 360}, "video-player.rml");
		document.Show();
		m_windowMenus[m_videoPlayerWindow] =
			std::make_unique<ui::MainMenu>(m_keys, *m_shell.find(m_videoPlayerWindow), document);
		m_videoPlayer = std::make_unique<ui::VideoPlayer>(
			m_binding, m_strings, document, [this] { return m_engine.playbackPosition(); });
		m_videoSettingsChanged = m_binding.on("settings.changed",
			[this](const engine::Event& event)
			{
				const engine::Json& values = event.data.at("values");
				const auto found = values.find("video.settings");
				if (found == values.end() || !found->is_object())
					return;
				const std::string before = m_videoPlayerSettings.is_object()
					? m_videoPlayerSettings.value("playerSize", std::string())
					: std::string();
				m_videoPlayerSettings = *found;
				if (!before.empty() && before != m_videoPlayerSettings.value("playerSize", std::string()))
					applyVideoPlayerSize();
			});
		if (savedBounds)
			m_binding.send("video.get", engine::Json::object(),
				[this](const engine::Result& result)
				{
					if (result.ok() && m_shell.find(m_videoPlayerWindow) != nullptr)
						m_videoPlayerSettings = result.value;
				});
		else
			applyVideoPlayerSize();
		m_docking.saveWindows();
		return m_videoPlayer.get();
	}

	void AppUi::applyVideoPlayerSize()
	{
		if (m_shell.find(m_videoPlayerWindow) == nullptr)
			return;
		m_binding.sendQuietly("video.get", engine::Json::object(),
			[this](const engine::Result& result)
			{
				if (!result.ok() || m_shell.find(m_videoPlayerWindow) == nullptr)
					return;
				m_videoPlayerSettings = result.value;
				const std::string mode = result.value.at("playerSize").get<std::string>();
				if (mode == "fullscreen")
					return; // Fullscreen Mode needs a real full screen window (docs/features/video.md)
				// The playing video's own size at the mode's scale.
				double scale = 1.0;
				if (mode == "quarter")
					scale = 0.25;
				else if (mode == "half")
					scale = 0.5;
				else if (mode == "double")
					scale = 2.0;
				const engine::Json framePosition = {{"position", m_engine.playbackPosition()}};
				m_binding.sendQuietly("video.frameAt", framePosition,
					[this, scale](const engine::Result& frame)
					{
						if (!frame.ok() || m_shell.find(m_videoPlayerWindow) == nullptr ||
							frame.value.at("event").is_null())
							return;
						const engine::Json eventId = frame.value.at("event");
						m_binding.sendQuietly("project.get", engine::Json::object(),
							[this, scale, eventId](const engine::Result& read)
							{
								if (!read.ok() || m_shell.find(m_videoPlayerWindow) == nullptr)
									return;
								const engine::Json& project = read.value;
								uint64_t mediaId = 0;
								for (const engine::Json& event : project.value("videoEvents", engine::Json::array()))
									if (event.at("id") == eventId)
										mediaId = event.at("media").get<uint64_t>();
								const engine::Json* video = nullptr;
								for (const engine::Json& item : project.at("media"))
									if (item.at("id") == mediaId && item.contains("video"))
										video = &item.at("video");
								if (video == nullptr)
									return;
								m_shell.setMaximized(
									m_videoPlayerWindow, false); // a maximized window ignores set bounds
								ui::Rect bounds = m_shell.bounds(m_videoPlayerWindow);
								bounds.width = static_cast<int>(video->at("width").get<double>() * scale);
								bounds.height = static_cast<int>(video->at("height").get<double>() * scale);
								m_shell.setBounds(m_videoPlayerWindow, bounds);
							});
					});
			});
	}

	ui::OnScreenKeyboard* AppUi::toggleKeyboard()
	{
		const bool open = m_keyboard != nullptr && m_shell.find(m_keyboardWindow) != nullptr;
		m_keyboard.reset();
		if (open)
		{
			m_shell.close(m_keyboardWindow);
			m_docking.saveWindows();
			return nullptr;
		}
		ui::WindowSpec spec;
		spec.title = m_strings.text("onscreenKeyboard.title");
		spec.size = {640, 200};
		spec.bounds = m_docking.bounds("onScreenKeyboard");
		spec.hidden = m_hidden;
		const ui::Window& window = m_shell.open(spec);
		m_keyboardWindow = window.id();
		const std::filesystem::path file = m_resources / "ui" / "onscreen-keyboard.rml";
		Rml::ElementDocument* document = window.context().LoadDocument(file.generic_u8string());
		if (document == nullptr)
		{
			m_shell.close(m_keyboardWindow);
			throw std::runtime_error("cannot load the on-screen keyboard from " + file.u8string());
		}
		document->Show();
		// The octave, velocity and display mode, user settings (ui.onScreenKeyboard).
		if (const engine::Result saved =
				engine::Client(m_engine).call("settings.get", {{"key", "ui.onScreenKeyboard"}});
			saved.ok())
		{
			const engine::Json& value = saved.value.at("value");
			m_keyboardSettings = {
				value.value("octave", 3), value.value("velocity", 100), value.value("display", "") == "computer"};
		}
		m_keyboard = std::make_unique<ui::OnScreenKeyboard>(m_binding, *document, m_keyboardSettings,
			[this](Rml::Input::KeyIdentifier position) { return m_shell.keyLabel(position); });
		m_docking.saveWindows();
		return m_keyboard.get();
	}

	ui::TempoEditor* AppUi::toggleTempoEditor()
	{
		const bool open = m_tempoEditor != nullptr && m_shell.find(m_tempoWindow) != nullptr;
		m_tempoEditor.reset();
		if (open)
		{
			m_shell.close(m_tempoWindow);
			m_docking.saveWindows();
			return nullptr;
		}
		ui::WindowSpec spec;
		spec.title = m_strings.text("tempoEditor.title");
		spec.size = {800, 400};
		spec.bounds = m_docking.bounds("tempoTrack");
		spec.hidden = m_hidden;
		const ui::Window& window = m_shell.open(spec);
		m_tempoWindow = window.id();
		const std::filesystem::path file = m_resources / "ui" / "tempo-editor.rml";
		Rml::ElementDocument* document = window.context().LoadDocument(file.generic_u8string());
		if (document == nullptr)
		{
			m_shell.close(m_tempoWindow);
			throw std::runtime_error("cannot load the tempo track editor from " + file.u8string());
		}
		document->Show();
		m_tempoEditor = std::make_unique<ui::TempoEditor>(m_engine, m_binding, m_strings, *document);
		m_tempoEditor->onDialog(
			[this](const std::string& file)
			{
				if (ui::Window* found = m_shell.find(m_tempoWindow))
					openDialog(*found, file.c_str());
			});
		m_docking.saveWindows();
		return m_tempoEditor.get();
	}

	void AppUi::openArranger()
	{
		if (m_shell.find(m_arrangerWindow) != nullptr)
			m_shell.raise(m_arrangerWindow);
		else
			toggleArranger();
	}

	void AppUi::toggleArranger()
	{
		if (m_shell.find(m_arrangerWindow) != nullptr)
		{
			m_shell.close(m_arrangerWindow);
			m_docking.saveWindows();
			return;
		}
		openWindow(
			m_arrangerWindow, "arranger", m_strings.text("arrangerEditor.title"), {640, 360}, "arranger-editor.rml")
			.Show();
		m_docking.saveWindows();
	}

	void AppUi::toggleAdmAuthoring()
	{
		if (m_shell.find(m_admWindow) != nullptr)
		{
			m_shell.close(m_admWindow);
			m_docking.saveWindows();
			return;
		}
		openWindow(m_admWindow, "admAuthoring", m_strings.text("adm.title"), {760, 420}, "adm-authoring.rml").Show();
		m_docking.saveWindows();
	}

	void AppUi::toggleMmcMaster()
	{
		if (m_shell.find(m_mmcMasterWindow) != nullptr)
			m_shell.close(m_mmcMasterWindow);
		else
			openWindow(m_mmcMasterWindow, "mmcMaster", m_strings.text("mmcMaster.title"), {380, 130}, "mmc-master.rml")
				.Show();
		m_docking.saveWindows();
	}

	void AppUi::toggleControlRoom()
	{
		if (m_shell.find(m_controlRoomWindow) != nullptr)
			m_shell.close(m_controlRoomWindow);
		else
			openWindow(
				m_controlRoomWindow, "controlRoom", m_strings.text("controlRoom.title"), {340, 640}, "control-room.rml")
				.Show();
		m_docking.saveWindows();
	}

	void AppUi::toggleHeadTracking()
	{
		if (m_shell.find(m_headTrackingWindow) != nullptr)
			m_shell.close(m_headTrackingWindow);
		else
			openWindow(m_headTrackingWindow, "headTracking", m_strings.text("headTracking.title"), {320, 240},
				"head-tracking.rml")
				.Show();
		m_docking.saveWindows();
	}

	ui::PerformanceMonitor* AppUi::togglePerformanceMonitor()
	{
		const bool open = performanceMonitor() != nullptr;
		m_performanceMonitor.reset();
		if (open)
		{
			m_shell.close(m_performanceMonitorWindow);
		}
		else
		{
			Rml::ElementDocument& document = openWindow(m_performanceMonitorWindow, "performanceMonitor",
				m_strings.text("performanceMonitor.title"), {460, 560}, "performance-monitor.rml");
			m_performanceMonitor = std::make_unique<ui::PerformanceMonitor>(m_binding, m_strings, document);
			hookReload(document,
				[this](Rml::ElementDocument& loaded)
				{
					m_performanceMonitor.reset();
					m_performanceMonitor = std::make_unique<ui::PerformanceMonitor>(m_binding, m_strings, loaded);
				});
			document.Show();
		}
		m_docking.saveWindows();
		return m_performanceMonitor.get();
	}

	Rml::ElementDocument& AppUi::openWindow(
		ui::WindowId& id, const char* name, std::string title, ui::Size size, const char* document)
	{
		ui::WindowSpec spec;
		spec.title = std::move(title);
		spec.size = size;
		spec.bounds = m_docking.bounds(name);
		spec.hidden = m_hidden;
		const ui::Window& window = m_shell.open(spec);
		id = window.id();
		const std::filesystem::path file = m_resources / "ui" / document;
		Rml::ElementDocument* loaded = window.context().LoadDocument(file.generic_u8string());
		if (loaded == nullptr)
		{
			m_shell.close(id);
			throw std::runtime_error("cannot load the window " + file.u8string());
		}
		return *loaded;
	}

	ui::FileFilter AppUi::fileFilter(const char* nameId, std::string extensions) const
	{
		return ui::FileFilter{m_strings.text(nameId), std::move(extensions)};
	}

	ui::FileFilter AppUi::allFilesFilter() const
	{
		return fileFilter("fileDialog.allFiles", "*");
	}

	void AppUi::chooseImport(
		ui::Window& window, std::string title, std::vector<ui::FileFilter> filters, bool many, bool clipsOnly)
	{
		ui::FileDialog dialog;
		dialog.title = std::move(title);
		dialog.filters = std::move(filters);
		dialog.many = many;
		dialog.parent = window.id();
		m_shell.showFileDialog(dialog,
			[this, clipsOnly](const ui::FileDialogResult& result)
			{
				if (!result.error.empty())
					logging::warning("The file dialog failed: {}", result.error);
				if (result.files.empty() || !m_eventDisplay)
					return;
				std::vector<std::string> files;
				files.reserve(result.files.size());
				for (const std::filesystem::path& file : result.files)
					files.push_back(file.u8string());
				// File > Import goes onto the selected track (#480), the pool's Import Medium into the pool only.
				if (clipsOnly)
					m_eventDisplay->importFiles(files, std::nullopt, std::nullopt, true);
				else
					m_eventDisplay->importToSelection(
						files, m_trackList ? m_trackList->selection() : std::vector<uint64_t>());
			});
	}

	void AppUi::chooseMidiImport(ui::Window& window, bool newProject)
	{
		ui::FileDialog dialog;
		dialog.title = m_strings.text("fileDialog.importMidiFile");
		dialog.filters = {fileFilter("fileDialog.midiFiles", "mid;midi;smf"), allFilesFilter()};
		dialog.parent = window.id();
		m_shell.showFileDialog(dialog,
			[this, newProject, id = window.id()](const ui::FileDialogResult& result)
			{
				if (!result.error.empty())
					logging::warning("The file dialog failed: {}", result.error);
				ui::Window* found = m_shell.find(id);
				if (result.files.empty() || !m_eventDisplay || found == nullptr)
					return;
				const std::vector<std::string> files{result.files.front().u8string()};
				if (!newProject)
				{
					m_eventDisplay->importMidi(files);
					return;
				}
				m_files.newProject(*found,
					[this, files]
					{
						if (m_eventDisplay)
							m_eventDisplay->importMidi(files, true);
					});
			});
	}

	void AppUi::addMixers()
	{
		// The mixer in the lower zone (reference manual pp. 434-436), with a view of its own.
		m_docking.add({"mixer", "panel.mixer", "project", "lower", [this](Rml::Element& element)
			{
				auto mixer = std::make_shared<ui::Mixer>(m_binding, m_strings, m_meters, m_docking, element, "lower",
					ui::MixerKind::LowerZone, mixerActions());
				m_lowerMixer = mixer;
				syncNewMixer(*mixer);
				return mixer;
			}});
		m_keys.add({"window.lowerZoneMixer",
			"Shows the mixer in the project window's lower zone, or hides the zone while it shows the mixer; while the "
			"panel is in a window of its own, it brings that window to the front with the focus.",
			[this](ui::Window&, Rml::Element*)
			{
				if (m_docking.showing("mixer") && m_docking.windowOf("mixer") == nullptr)
					m_docking.setVisible("project", "lower", false);
				else
					m_docking.open("mixer");
			}});
		m_keys.bind({"Alt+F3", "window.lowerZoneMixer"});
		// The mixer windows (pp. 437-462), each with the Visibility, History and Snapshots tabs at the top of its left
		// zone and the Zones tab at the bottom (p. 439).
		for (int number = 1; number <= static_cast<int>(m_mixers.size()); ++number)
		{
			const std::string name = "mixer" + std::to_string(number);
			m_docking.add({name + "Visibility", "panel.visibility", name, "left", [this, number](Rml::Element& element)
				{
					if (ui::Mixer* found = mixer(number))
						found->showVisibility(element);
					return std::shared_ptr<void>();
				}});
			m_docking.add({name + "History", "panel.history", name, "left", [this, number](Rml::Element& element)
				{
					if (ui::Mixer* found = mixer(number))
						found->showHistory(element);
					return std::shared_ptr<void>();
				}});
			m_docking.add({name + "Snapshots", "panel.snapshots", name, "left", [this, number](Rml::Element& element)
				{
					if (ui::Mixer* found = mixer(number))
						found->showSnapshots(element);
					return std::shared_ptr<void>();
				}});
			m_docking.add({name + "Zones", "panel.zones", name, "left", [this, number](Rml::Element& element)
				{
					if (ui::Mixer* found = mixer(number))
						found->showZones(element);
					return std::shared_ptr<void>();
				}});
			// The control room in the window's right zone (reference manual p. 520, docs/features/control-room.md),
			// which Show/Hide Right Zone shows there.
			m_docking.add({name + "ControlRoom", "panel.controlRoom", name, "right", [this](Rml::Element& element)
				{ return std::make_shared<ui::ControlRoomPanel>(m_binding, m_strings, element); }});
			m_keys.add({number == 1 ? std::string("window.mixer") : "window.mixer" + std::to_string(number),
				number == 1 ? std::string("Opens or closes the mixer window.")
							: "Opens or closes mixer window " + std::to_string(number) + ".",
				// Later in the step: the key may be the mixer window's own, which closing it would destroy.
				[this, number](ui::Window&, Rml::Element*) { m_shell.post([this, number] { toggleMixer(number); }); }});
		}
		m_keys.bind({"F3", "window.mixer"});
		// Recall Snapshot 1 to 10 (reference manual pp. 451-453), without default keys: as the window's mixer recalls,
		// else another open one's, so that they warn before deleting plug-in automation as the mixer does (p. 454).
		for (int number = 1; number <= static_cast<int>(engine::g_maxMixerSnapshots); ++number)
			m_keys.add({"mixer.recallSnapshot" + std::to_string(number),
				"Recall Snapshot " + std::to_string(number) + ": recalls mixer snapshot " + std::to_string(number) +
					" with the recall settings, as the mixer's Snapshot Functions menu does.",
				[this, number](ui::Window& window, Rml::Element*)
				{
					ui::Mixer* mixer = window.id() == m_main.id() ? lowerZoneMixer() : nullptr;
					for (const MixerWindow& each : m_mixers)
						if (each.mixer && (mixer == nullptr || each.window == window.id()))
							mixer = each.mixer.get();
					if (mixer == nullptr)
						mixer = lowerZoneMixer();
					if (mixer != nullptr)
						mixer->recallSnapshot(number);
					else
						recallSnapshot(window, ui::MixerSnapshots::recallParameters(*m_snapshotRecall, number, {}));
				}});
		// Edit Channel Settings (reference manual p. 500).
		m_keys.add({"window.channelSettings",
			"Opens the channel settings window for the first selected track's channel (Edit Channel Settings).",
			[this](ui::Window&, Rml::Element*)
			{
				if (m_trackList && !m_trackList->selection().empty())
					m_shell.post([this, track = m_trackList->selection().front()] { openChannelSettings(track); });
			}});
		m_keys.enableWhen("window.channelSettings",
			[this](ui::Window&, Rml::Element*) { return m_trackList != nullptr && !m_trackList->selection().empty(); });
		// The Mackie Control's EDIT: a second press closes the window (reference manual p. 50).
		m_keys.add({"window.channelSettingsToggle",
			"Opens the channel settings window for the first selected track's channel, or closes it.",
			[this](ui::Window&, Rml::Element*) { toggleChannelSettings(); }});
		m_keys.enableWhen("window.channelSettingsToggle", [this](ui::Window&, Rml::Element*)
			{ return channelSettings() != nullptr || (m_trackList != nullptr && !m_trackList->selection().empty()); });
		// Edit Channel Settings for a track named by a control outside the track list, such as a side-chain source in
		// the Side-Chain Routing panel (#74).
		m_lua.addFunction("ui.editChannel",
			[this](const engine::Json& parameters)
			{
				const auto track = parameters.at("track").get<uint64_t>();
				m_shell.post([this, track] { openChannelSettings(track); });
				return engine::Json::object();
			});
		// The audio channels that can be a side-chain source of a slot or hosted instrument (#74): those whose audio
		// doesn't come back to it (ui::routesTo), for the Side-Chain Routing panel
		// (resources/ui/sidechain-routing.rml).
		m_lua.addFunction("ui.sideChainSources",
			[](const engine::Json& parameters)
			{
				const engine::Json& project = parameters.at("project");
				const uint64_t slot = parameters.at("slot").get<uint64_t>();
				engine::Json channels = engine::Json::array();
				for (const engine::Json& channel : project.at("channels"))
					if (channel.at("format") != "none" &&
						!ui::routesTo(project, slot, channel.at("id").get<uint64_t>()))
						channels.push_back(channel.at("id"));
				return engine::Json{{"channels", std::move(channels)}};
			});
	}

	ui::MixerActions AppUi::mixerActions()
	{
		ui::MixerActions actions;
		actions.link = m_mixerLink;
		actions.modulators = modulatorActions();
		actions.choosePicture = [this](const Rml::Element& from, uint64_t track) { choosePicture(from, track); };
		// Later in the step: the click may be in the channel settings window, which opening it would rebuild.
		actions.editChannel = [this](uint64_t track) { m_shell.post([this, track] { openChannelSettings(track); }); };
		// A double click on a strip's panner miniature (reference manual p. 815).
		actions.openPanner = [this](const ui::PannerSource& source)
		{ m_shell.post([this, source] { openPanner(source.channel, source.send, source.cue); }); };
		// Remote Control Editor in a plug-in panel's context menu (reference manual p. 1083), later in the step.
		actions.openRemoteControlEditor = [this](uint64_t slot)
		{ m_shell.post([this, slot] { openRemoteControlEditor(slot); }); };
		actions.openDevicePanel = [this](const std::string& device, const std::string& panel)
		{ m_shell.post([this, device, panel] { openDevicePanel(device, panel); }); };
		// Show Automated QC Assignments (reference manual pp. 1012-1013): opens the automation tracks in the project
		// window, later in the step.
		actions.showAutomation = [this](uint64_t track, const std::vector<engine::Json>& targets)
		{
			m_shell.post(
				[this, track, targets]
				{
					if (m_eventDisplay)
						m_eventDisplay->showAutomationTargets(track, targets);
				});
		};
		// Add Effect Track to Send (p. 554): the add track dialog's effect page, in the mixer's window, later in the
		// step, outside the drop-down list's event. The new track goes below the track whose send it is.
		actions.addEffectTrack = [this](Rml::Element& from, uint64_t track, int send)
		{
			for (const ui::Window* window : m_shell.windows())
				if (&window->context() == from.GetContext())
					m_shell.post(
						[this, id = window->id(), track, send]
						{
							if (ui::Window* found = m_shell.find(id))
								openOnce(*found, "add-track.rml", m_addTrack,
									{{"type", "effect"}, {"tracks", std::to_string(track)},
										{"send", std::to_string(send)}, {"below", std::to_string(track)}});
						});
		};
		// The Functions menu's Open Audio Connections (p. 462).
		actions.openAudioConnections = [this](const Rml::Element& /*from*/) { openSettings("audioConnections"); };
		// The Functions menu's Save Selected Channels and Load Selected Channels (pp. 462-463): the file dialog in the
		// mixer's window, later in the step, outside the menu's click; done gets the file chosen, or an empty path when
		// the dialog was cancelled or failed.
		actions.chooseChannelsFile =
			[this](const Rml::Element& from, bool save, std::function<void(const std::string& path)> done)
		{
			ui::FileDialog dialog;
			dialog.kind = save ? ui::FileDialogKind::Save : ui::FileDialogKind::Open;
			dialog.title = m_strings.text(save ? "fileDialog.saveSelectedChannels" : "fileDialog.loadSelectedChannels");
			dialog.filters = {fileFilter("fileDialog.mixerChannelSettings", "mcs"), allFilesFilter()};
			for (const ui::Window* window : m_shell.windows())
				if (&window->context() == from.GetContext())
					dialog.parent = window->id(); // the mixer's, e.g. on another monitor
			m_shell.showFileDialog(dialog,
				[done = std::move(done)](const ui::FileDialogResult& chosen)
				{
					if (!chosen.error.empty())
						logging::warning("The file dialog failed: {}", chosen.error);
					done(chosen.files.empty() ? std::string() : chosen.files.front().u8string());
				});
		};
		actions.snapshotRecall = m_snapshotRecall;
		actions.recallSnapshot = [this](const Rml::Element& from, engine::Json parameters)
		{
			ui::Window* window = &m_main;
			for (ui::Window* each : m_shell.windows())
				if (&each->context() == from.GetContext())
					window = each;
			recallSnapshot(*window, std::move(parameters));
		};
		// Sync Selection in Project Window and Mixer (reference manual p. 1600): the tracks of the selected channels,
		// without those the track list hides, are selected in the project window and the other mixers.
		actions.selected = [this](const ui::Mixer& from, const std::vector<uint64_t>& tracks)
		{
			if (!m_syncSelection || !m_trackList)
				return;
			std::vector<uint64_t> shown;
			std::copy_if(tracks.begin(), tracks.end(), std::back_inserter(shown),
				[this](uint64_t track) { return m_trackList->shows(track); });
			if (shown.empty() && !tracks.empty())
				return;
			m_trackList->deselectLanes(); // so that Paste doesn't go onto an automation track selected before (#2876)
			m_trackList->select(shown);
			syncMixers(&from);
		};
		actions.wentTo = [this](uint64_t track)
		{
			if (m_trackList)
				m_trackList->select({track});
		};
		// Freeze Channel on a strip (reference manual pp. 220, 991-993): the track list opens the freeze or unfreeze
		// options for the strip's track in the strip's window, later in the step, outside the click.
		actions.freezeChannel = [this](Rml::Element& from, uint64_t track)
		{
			m_shell.post(
				[this, from = from.GetObserverPtr(), track]
				{
					if (m_trackList && from)
						m_trackList->freezeChannelSettings(from.get(), track);
				});
		};
		return actions;
	}

	void AppUi::useSystemMenuBar()
	{
		m_barWindow = [this]() -> ui::Window&
		{
			ui::Window* focused = m_shell.find(m_windows.focusedWindow());
			return focused != nullptr ? *focused : m_main;
		};
		m_docking.hideMenuBars();
		m_keys.remove("window.menuBar");
		applyKeySettings(); // makes the main menu again, with m_barWindow
		m_shell.setSystemMenuBar({m_menu->systemMenus(), [this](const std::string& menu)
			{
				std::vector<ui::SystemMenuItem> items;
				if (m_menu)
					items = m_menu->systemItems(menu,
						[this](std::function<void()> chosen)
						{
							m_shell.post(
								[this, chosen = std::move(chosen)]
								{
									if (m_shell.fileDialogs().empty()) // one may have opened while the menu was open
										chosen();
								});
						});
				// The OS's file dialogs leave its menu bar to the mouse: nothing may run on the project behind them.
				if (!m_shell.fileDialogs().empty())
					disable(items);
				return items;
			}});
	}

	void AppUi::syncMixers(const ui::Mixer* except)
	{
		if (!m_syncSelection || !m_trackList)
			return;
		const std::vector<uint64_t> tracks = m_trackList->selection();
		if (m_syncedTracks == tracks)
			return;
		m_syncedTracks = tracks;
		if (tracks.empty() && !m_trackList->selectedRows().empty())
			return; // only a bus's row
		if (ui::Mixer* lower = lowerZoneMixer(); lower != nullptr && lower != except)
			lower->selectTracks(tracks);
		for (const MixerWindow& window : m_mixers)
			if (window.mixer && window.mixer.get() != except)
				window.mixer->selectTracks(tracks);
	}

	void AppUi::syncNewMixer(ui::Mixer& mixer)
	{
		if (m_syncSelection && m_trackList)
			mixer.selectTracks(m_trackList->selection());
	}

	void AppUi::updateMenus()
	{
		if (m_menu)
			m_menu->update();
		for (auto it = m_windowMenus.begin(); it != m_windowMenus.end();)
		{
			if (m_shell.find(it->first) == nullptr)
			{
				it = m_windowMenus.erase(it); // the menu holds the window
				continue;
			}
			it->second->update();
			++it;
		}
	}

	void AppUi::updateMixerWindows()
	{
		for (MixerWindow& shown : m_mixers)
			if (shown.mixer && m_shell.find(shown.window) == nullptr)
				shown.mixer.reset(); // the user closed its window
		if (m_channelSettings.mixer && m_shell.find(m_channelSettings.window) == nullptr)
			m_channelSettings.mixer.reset();
		for (auto other = m_moreChannelSettings.begin(); other != m_moreChannelSettings.end();)
			other =
				m_shell.find(other->second.window) == nullptr ? m_moreChannelSettings.erase(other) : std::next(other);
		// The channel settings windows that follow follow the track selection (reference manual p. 499).
		std::vector<ui::Mixer*> following;
		if (channelSettings() != nullptr && channelSettings()->follows())
			following.push_back(channelSettings());
		for (auto& [number, other] : m_moreChannelSettings)
			if (other.mixer->follows())
				following.push_back(other.mixer.get());
		if (!following.empty() && m_trackList)
		{
			// Each window on its own: another one may have gone to a track and selected it.
			const std::vector<uint64_t> tracks = m_trackList->selection();
			for (ui::Mixer* settings : following)
				if (!tracks.empty() && settings->track() != tracks.front())
					settings->showTrack(tracks.front());
		}
	}

	void AppUi::toggleChannelSettings()
	{
		// Later in the step: the key may be the channel settings window's own, which closing it would destroy.
		m_shell.post(
			[this]
			{
				if (channelSettings() != nullptr)
				{
					m_channelSettings.mixer.reset();
					m_shell.close(m_channelSettings.window);
					m_channelSettings.window = 0;
					m_docking.saveWindows();
					return;
				}
				if (m_trackList && !m_trackList->selection().empty())
					openChannelSettings(m_trackList->selection().front());
			});
	}

	ui::Mixer* AppUi::openChannelSettings(uint64_t track)
	{
		std::vector<MixerWindow*> open; // the first window first
		if (channelSettings() != nullptr)
			open.push_back(&m_channelSettings);
		for (auto& [number, other] : m_moreChannelSettings)
			if (m_shell.find(other.window) != nullptr)
				open.push_back(&other);
		const auto shows = [track](const MixerWindow* window) { return window->mixer->track() == track; };
		const auto follows = [](const MixerWindow* window) { return window->mixer->follows(); };
		auto found = std::find_if(open.begin(), open.end(), shows);
		if (found == open.end())
			found = std::find_if(open.begin(), open.end(), follows);
		MixerWindow* shown = found != open.end() ? *found : nullptr;
		if (shown != nullptr && !m_hidden)
			m_shell.raise(shown->window);
		if (shown == nullptr)
		{
			// The first window, or else another one with the next free number.
			int number = channelSettings() != nullptr ? 2 : 1;
			while (number > 1 && m_moreChannelSettings.count(number) != 0)
				++number;
			shown = number == 1 ? &m_channelSettings : &m_moreChannelSettings[number];
			const std::string name = number == 1 ? "channelSettings" : "channelSettings" + std::to_string(number);
			shown->mixer.reset();
			ui::WindowSpec spec;
			spec.title = m_strings.text("channelSettings.title");
			spec.size = {1000, 560};
			spec.bounds = m_docking.bounds(name);
			spec.hidden = m_hidden;
			const ui::Window& window = m_shell.open(spec);
			shown->window = window.id();
			const std::filesystem::path file = m_resources / "ui" / "channel-settings.rml";
			Rml::ElementDocument* document = window.context().LoadDocument(file.generic_u8string());
			Rml::Element* root = document != nullptr ? document->GetElementById("mixer") : nullptr;
			if (root == nullptr)
			{
				m_shell.close(shown->window);
				shown->window = 0;
				throw std::runtime_error("cannot load the channel settings window from " + file.u8string());
			}
			document->Show();
			shown->mixer = std::make_unique<ui::Mixer>(m_binding, m_strings, m_meters, m_docking, *root, std::string(),
				ui::MixerKind::ChannelSettings, mixerActions());
			m_docking.attach(name, *document);
		}
		shown->mixer->showTrack(track);
		if (m_trackList)
			m_trackList->select({track});
		return shown->mixer.get();
	}

	ui::PannerPanel* AppUi::openPanner(uint64_t channel, int send, int cue)
	{
		if (channel == 0)
			return nullptr;
		if (m_pannerPanel == nullptr || m_shell.find(m_pannerWindow) == nullptr)
		{
			m_pannerPanel.reset();
			m_pannerWindow = 0;
			ui::WindowSpec spec;
			spec.title = m_strings.text("panner.title");
			spec.size = {560, 700};
			spec.hidden = m_hidden;
			const ui::Window& window = m_shell.open(spec);
			m_pannerWindow = window.id();
			const std::filesystem::path file = m_resources / "ui" / "panner.rml";
			Rml::ElementDocument* document = window.context().LoadDocument(file.generic_u8string());
			Rml::Element* root = document != nullptr ? document->GetElementById("panner") : nullptr;
			if (root == nullptr)
			{
				m_shell.close(m_pannerWindow);
				m_pannerWindow = 0;
				throw std::runtime_error("cannot load the panner window from " + file.u8string());
			}
			document->Show();
			m_pannerPanel = std::make_shared<ui::PannerPanel>(m_binding, m_strings, m_projectReads, *root);
		}
		else if (!m_hidden)
		{
			m_shell.raise(m_pannerWindow);
		}
		m_pannerPanel->show({channel, send, cue});
		return m_pannerPanel.get();
	}

	std::vector<ui::WindowId> AppUi::channelSettingsWindows()
	{
		std::vector<ui::WindowId> windows;
		if (channelSettings() != nullptr)
			windows.push_back(m_channelSettings.window);
		for (const auto& [number, window] : m_moreChannelSettings)
			if (m_shell.find(window.window) != nullptr)
				windows.push_back(window.window);
		return windows;
	}

	void AppUi::addEditors()
	{
		// The editor window's left zone: the Visibility tab and the inspector's Global Tracks section (pp. 1144-1149).
		m_docking.add({"editorVisibility", "panel.visibility", "editorWindow", "left", [this](Rml::Element& element)
			{
				return std::make_shared<ui::MidiEditor>(
					m_binding, m_strings, m_projectReads, element, "window", ui::EditorPart::Visibility);
			}});
		m_docking.add({"editorInspector", "panel.inspector", "editorWindow", "left", [this](Rml::Element& element)
			{
				return std::make_shared<ui::MidiEditor>(
					m_binding, m_strings, m_projectReads, element, "window", ui::EditorPart::GlobalTracks);
			}});
		m_editorSubscriptions.push_back(
			m_binding.on("editor.changed", [this](const engine::Event& event) { followEditor(event.data); }));
		m_editorSubscriptions.push_back(m_binding.on(
			"sampleEditor.changed", [this](const engine::Event& event) { followSampleEditor(event.data); }));
		// A new project closes the editors.
		const auto request = [this]
		{
			for (const char* editor : {"window", "lower"})
				m_binding.send("editor.get", {{"editor", editor}},
					[this](const engine::Result& result)
					{
						if (result.ok())
							followEditor(result.value);
					});
			m_binding.send("sampleEditor.get", engine::Json::object(),
				[this](const engine::Result& result)
				{
					if (result.ok())
						followSampleEditor(result.value);
				});
		};
		m_editorSubscriptions.push_back(m_binding.on("project.reset", [request](const engine::Event&) { request(); }));
		request();
		// Open/Close Editor (Mod+E and Return, p. 1189) opens the selected MIDI parts, or else the selected audio parts
		// (p. 692), where a double click opens them, by default in the lower zone (pp. 87, 1603), or closes that editor
		// without any; Open Editor in Lower Zone does the same in the lower zone. Without parts, Open/Close Editor
		// opens the first selected audio event in the sample editor window (p. 613), or closes that too.
		for (const bool lower : {false, true})
		{
			m_keys.add({lower ? "window.lowerZoneEditor" : "editor.openClose",
				lower
					? "Opens the selected MIDI parts or audio parts in the editor in the project window's lower zone, "
					  "or closes it."
					: "Opens the selected MIDI parts or audio parts in the editor where a double click opens them "
					  "(the preference editing.doubleClickOpensEditorIn: the lower zone or the editor window), or else "
					  "the first selected audio event in the sample editor, or closes them.",
				[this, lower](ui::Window&, Rml::Element*)
				{
					const std::string editor = lower ? "lower" : doubleClickEditor();
					const std::vector<uint64_t> parts = selectedParts();
					if (!parts.empty())
					{
						openEditor(editor, parts);
					}
					else if (const std::vector<uint64_t> events = selected("audioEvents"); !events.empty() && !lower)
					{
						openSampleEditor(events.front());
					}
					else
					{
						m_binding.send("editor.close", {{"editor", editor}});
						if (!lower)
							m_binding.send("sampleEditor.close");
					}
				}});
		}
		m_keys.bind({"Mod+E", "editor.openClose", engine::Json::object(), "project"});
		m_keys.bind({"Return", "editor.openClose", engine::Json::object(), "project"});
		// The MIDI menu's Open Key Editor (reference manual p. 1189), Open Drum Editor (p. 1221) and Open List Editor
		// (p. 1243): the selected MIDI parts in the editor window, with that editor.
		const auto editsMidi = [this] // whether the editor window shows MIDI parts
		{
			const auto view = m_editorViews.find("window");
			return view != m_editorViews.end() && view->value("open", false) &&
				view->value("content", std::string()) != "audioPart";
		};
		for (const auto& [command, content, description] : {
				 std::tuple{"editor.openKey", "key",
					 "Opens the selected MIDI parts, or in the editor window its parts, in the key editor window."},
				 std::tuple{"editor.openDrum", "drum",
					 "Opens the selected MIDI parts, or in the editor window its parts, in the drum editor window."},
				 std::tuple{"editor.openList", "list",
					 "Opens the selected MIDI parts, or in the editor window its parts, in the list editor window."},
			 })
		{
			m_keys.add({command, description,
				[this, editsMidi, content = std::string(content)](ui::Window& window, Rml::Element*)
				{
					// From the editor window's own MIDI menu (#2899): its parts, active part and selection stay.
					if (window.id() == m_editor.window)
					{
						if (editsMidi())
							m_binding.send("editor.set", {{"editor", "window"}, {"content", content}});
						return;
					}
					const std::vector<uint64_t> parts = selected("midiParts");
					if (!parts.empty())
						openEditor("window", parts, content);
				}});
			m_keys.enableWhen(command, [this, editsMidi](ui::Window& window, Rml::Element*)
				{ return window.id() == m_editor.window ? editsMidi() : !selected("midiParts").empty(); });
		}
		// Edit In-Place (Mod+Shift+I, reference manual p. 1261) opens or closes the in-place editors of the selected
		// MIDI and instrument tracks, MIDI > Open In-Place Editor opens them (p. 1259). Both wait for such a track to
		// be selected.
		for (const auto& [id, open, description] :
			{std::tuple{"editor.editInPlace", false,
				 "Opens or closes the in-place editors of the selected MIDI and instrument tracks."},
				std::tuple{"editor.openInPlace", true,
					"Opens the in-place editors of the selected MIDI and instrument tracks."}})
		{
			m_keys.add({id, description, [this, opens = open](ui::Window&, Rml::Element*)
				{
					engine::Json tracks = selectedNoteTracks();
					if (tracks.empty())
						return;
					engine::Json parameters = {{"tracks", std::move(tracks)}};
					if (opens)
						parameters["open"] = true;
					m_binding.send("editor.inPlace", parameters);
				}});
			m_keys.enableWhen(id, [this](ui::Window&, Rml::Element*) { return !selectedNoteTracks().empty(); });
		}
		m_keys.bind({"Mod+Shift+I", "editor.editInPlace", engine::Json::object(), "project"});
		// The Drum Map Setup's Load and Save (p. 1236): a drum map file into the project, and the drum map of the
		// editor window's active track into a file.
		m_keys.add({"drumMap.load", "Loads a drum map file into the project.", [this](ui::Window& window, Rml::Element*)
			{
				ui::FileDialog dialog;
				dialog.title = m_strings.text("fileDialog.loadDrumMap");
				dialog.filters = {fileFilter("fileDialog.drumMaps", "drm"), allFilesFilter()};
				dialog.parent = window.id();
				m_shell.showFileDialog(dialog,
					[this](const ui::FileDialogResult& result)
					{
						if (!result.error.empty())
							logging::warning("The file dialog failed: {}", result.error);
						if (!result.files.empty())
							m_binding.send("drumMap.import", {{"path", result.files.front().u8string()}});
					});
			}});
		m_keys.add({"drumMap.save", "Saves the drum map of the editor's active track as a drum map file.",
			[this](ui::Window& window, Rml::Element*) { saveDrumMap(window.id()); }});
		// The Drum Map Setup (pp. 1235-1237), also from the drum editor's Map menu. Its Save chooses the file for the
		// map it shows (gnubase.ui.saveDrumMap); its Load runs drumMap.load.
		m_keys.add({"drumMap.setup",
			"Opens the Drum Map Setup, which lists the project's drum maps and changes them and their sounds.",
			[this](ui::Window& window, Rml::Element*) { openDrumMaps(window); }});
		m_lua.addFunction("ui.saveDrumMap",
			[this](const engine::Json& parameters)
			{
				chooseDrumMapFile(callingWindow().id(), parameters.value("map", uint64_t{0}));
				return engine::Json::object();
			});
		// The pattern editor (#181, reference manual p. 895): the selected MIDI parts in the editor window's pattern
		// editor, and Preset Management's Save Preset and Load Preset (pp. 932-933) for the editor's active track.
		m_keys.add({"editor.openPattern", "Opens the selected MIDI parts in the pattern editor window.",
			[this](ui::Window&, Rml::Element*)
			{
				const std::vector<uint64_t> parts = selected("midiParts");
				if (!parts.empty())
					openEditor("window", parts, "pattern");
			}});
		for (const bool save : {true, false})
			m_keys.add({save ? "pattern.savePreset" : "pattern.loadPreset",
				save ? "Saves the patterns of the editor's active track as a pattern preset."
					 : "Loads a pattern preset into the editor's active track.",
				[this, save](ui::Window& window, Rml::Element*) { patternPreset(window.id(), save); }});
		// Open Audio Part Editor (Audio menu, reference manual p. 692): the selected audio parts in the editor window.
		m_keys.add({"audio.openPartEditor", "Opens the selected audio parts in the audio part editor window.",
			[this](ui::Window&, Rml::Element*)
			{
				const std::vector<uint64_t> parts = selected("audioParts");
				if (!parts.empty())
					openEditor("window", parts);
			}});
		// Activate Next Part and Activate Previous Part (p. 702): the focused editor's parts, going round at the ends.
		for (const bool next : {true, false})
			m_keys.add({next ? "editor.activateNextPart" : "editor.activatePreviousPart",
				next ? "Activates the next part for editing in the focused editor."
					 : "Activates the previous part for editing in the focused editor.",
				[this, next](ui::Window& window, Rml::Element* zone)
				{
					if (ui::MidiEditor* editor = midiEditorOf(window, zone))
						editor->activatePart(next);
				}});
		m_keys.add({"editor.repeatLoop",
			"Fills the focused editor's active MIDI part up with the events of its independent track loop.",
			[this](ui::Window& window, Rml::Element* zone)
			{
				if (ui::MidiEditor* editor = midiEditorOf(window, zone))
					editor->repeatLoop();
			}});
		m_keys.enableWhen("editor.repeatLoop",
			[this](ui::Window& window, Rml::Element* zone)
			{
				const ui::MidiEditor* editor = midiEditorOf(window, zone);
				return editor != nullptr && editor->canRepeatLoop();
			});
	}

	ui::MidiEditor* AppUi::midiEditorOf(ui::Window& window, Rml::Element* zone)
	{
		if (window.id() == m_editor.window)
			return editorWindow();
		ui::MidiEditor* lower = lowerZoneEditor();
		if (lower == nullptr)
			return nullptr;
		if (const Rml::Element* focus = window.context().GetFocusElement(); focus != nullptr && lower->owns(focus))
			return lower;
		for (const Rml::Element* each = zone; each != nullptr; each = each->GetParentNode())
			if (each->GetId() == "lower-zone")
				return m_docking.showing("editor") ? lower : nullptr;
		return nullptr;
	}

	engine::Json AppUi::selectedNoteTracks() const
	{
		engine::Json tracks = engine::Json::array();
		if (!m_trackList || !m_eventDisplay || !m_eventDisplay->project().is_object())
			return tracks;
		const std::vector<uint64_t> selection = m_trackList->selection();
		for (const engine::Json& track : m_eventDisplay->project().at("tracks"))
			if ((track.at("type") == "midi" || track.at("type") == "instrument") &&
				std::find(selection.begin(), selection.end(), track.at("id").get<uint64_t>()) != selection.end())
				tracks.push_back(track.at("id"));
		return tracks;
	}

	std::vector<uint64_t> AppUi::selected(const char* kind) const
	{
		std::vector<uint64_t> found;
		if (!m_eventDisplay || !m_eventDisplay->project().is_object())
			return found;
		// By reference, not through Json::value's copy: the main menu asks for it in every frame (#1901).
		const engine::Json& project = m_eventDisplay->project();
		const auto items = project.find(kind);
		if (items == project.end())
			return found;
		const std::vector<uint64_t>& selection = m_eventDisplay->selection();
		for (const engine::Json& item : *items)
		{
			const auto id = item.at("id").get<uint64_t>();
			if (std::find(selection.begin(), selection.end(), id) != selection.end())
				found.push_back(id);
		}
		return found;
	}

	void AppUi::openSampleEditor(uint64_t event)
	{
		m_binding.send("sampleEditor.open", {{"event", event}});
		m_shell.raise(m_sampleEditor.window); // one that isn't open yet opens in front (followSampleEditor)
	}

	void AppUi::openEditor(const std::string& editor, const std::vector<uint64_t>& parts, const std::string& content)
	{
		engine::Json parameters = {{"editor", editor}, {"parts", parts}};
		if (!content.empty())
			parameters["content"] = content;
		m_binding.send("editor.open", parameters);
		if (editor != "lower")
		{
			m_shell.raise(m_editor.window); // one that isn't open yet opens in front (followEditor)
			return;
		}
		// Opening it explicitly brings the Editor tab forward, even from behind the Mixer, and the lower zone's editor
		// gets the keyboard focus (p. 100).
		m_docking.open("editor");
		m_docking.focus("project", "lower");
	}

	std::string AppUi::doubleClickEditor()
	{
		const engine::Result result =
			engine::Client(m_engine).call("settings.get", {{"key", "editing.doubleClickOpensEditorIn"}});
		return result.ok() && result.value.at("value") == "window" ? "window" : "lower";
	}

	std::vector<uint64_t> AppUi::selectedParts() const
	{
		const std::vector<uint64_t> parts = selected("midiParts");
		return parts.empty() ? selected("audioParts") : parts;
	}

	void AppUi::followSampleEditor(const engine::Json& view)
	{
		const bool open = view.at("open").get<bool>();
		const bool shown = m_sampleEditor.window != 0 && m_shell.find(m_sampleEditor.window) != nullptr;
		if (open == shown)
			return;
		m_sampleEditor.quantize.reset();
		m_sampleEditor.editor.reset();
		if (shown)
		{
			m_shell.close(m_sampleEditor.window);
			m_sampleEditor.window = 0;
			return;
		}
		ui::WindowSpec spec;
		spec.title = m_strings.text("sampleEditor.title");
		spec.size = {1000, 600};
		spec.bounds = m_docking.bounds("sampleEditor");
		spec.hidden = m_hidden;
		const ui::Window& window = m_shell.open(spec);
		m_sampleEditor.window = window.id();
		const std::filesystem::path file = m_resources / "ui" / "sample-editor.rml";
		Rml::ElementDocument* document = window.context().LoadDocument(file.generic_u8string());
		Rml::Element* root = document != nullptr ? document->GetElementById("sample-editor") : nullptr;
		if (root == nullptr)
		{
			m_shell.close(m_sampleEditor.window);
			m_sampleEditor.window = 0;
			logging::error("Cannot load the sample editor window from {}", file.u8string());
			return;
		}
		document->Show();
		m_sampleEditor.editor = std::make_unique<ui::SampleEditor>(
			m_binding, m_strings, *root, [this] { return m_engine.playbackPosition(); });
		m_sampleEditor.editor->onRegionDrop(
			[this](const engine::Json& region, float x, float y) { dropSampleRegion(region, x, y); });
		m_sampleEditor.editor->onSelectedTracks(
			[this] { return m_trackList ? m_trackList->selection() : std::vector<uint64_t>{}; });
		// The quantize functions of the sample editor's toolbar (p. 367), on the event it edits (quantizeTarget).
		if (Rml::Element* quantize = document->GetElementById("toolbar-quantize"))
			m_sampleEditor.quantize =
				std::make_unique<ui::QuantizePanel>(m_binding, m_strings, *quantize, ui::QuantizePanel::Layout::Toolbar,
					[this](const std::string& command)
					{
						if (ui::Window* window = m_shell.find(m_sampleEditor.window))
							m_keys.run(command, engine::Json::object(), *window, nullptr);
					});
		// The Process section's Processes menu, whose items are UI commands.
		m_windowMenus[window.id()] = std::make_unique<ui::MainMenu>(m_keys, *m_shell.find(window.id()), *document);
	}

	void AppUi::toggleLinkCursors()
	{
		if (!m_linkCursors)
		{
			const ui::MidiEditor* lower = lowerZoneEditor();
			if (lower == nullptr || !linksCursors(lower->view()))
				return;
		}
		setLinkCursors(!m_linkCursors);
	}

	void AppUi::setLinkCursors(bool on)
	{
		if (m_linkCursors == on)
			return;
		m_linkCursors = on;
		if (ui::MidiEditor* lower = lowerZoneEditor())
		{
			lower->refreshLinkCursors();
			if (on)
				followLinkedCursors();
		}
	}

	// The project window's stretch shown goes to the lower zone's key, drum or audio part editor (reference manual
	// p. 89).
	void AppUi::followLinkedCursors()
	{
		if (!m_linkCursors || m_linkingCursors || m_eventDisplay == nullptr)
			return;
		ui::MidiEditor* lower = lowerZoneEditor();
		if (lower == nullptr || !lower->view().value("open", false))
			return;
		const double length = m_eventDisplay->visibleLength();
		if (!(length > 0.0))
			return;
		const double start = m_eventDisplay->view().start;
		const bool linking = std::exchange(m_linkingCursors, true);
		if (ui::KeyEditor* keys = lower->keyEditor())
		{
			const time::TempoMap& tempo = m_eventDisplay->time().tempo;
			keys->setLinkedRange(tempo.toTicks(start), tempo.toTicks(start + length));
		}
		else if (ui::AudioPartEditor* audio = lower->audioPartEditor())
		{
			audio->setLinkedRange(start, length);
		}
		m_linkingCursors = linking;
	}

	// The lower zone editor's zoom or scroll goes back to the project window while they are linked.
	void AppUi::lowerViewChanged()
	{
		if (!m_linkCursors || m_linkingCursors || m_eventDisplay == nullptr)
			return;
		ui::MidiEditor* lower = lowerZoneEditor();
		if (lower == nullptr)
			return;
		const bool linking = std::exchange(m_linkingCursors, true);
		if (const ui::KeyEditor* keys = lower->keyEditor())
		{
			const auto [from, to] = keys->shownTicks();
			const time::TempoMap& tempo = m_eventDisplay->time().tempo;
			const double start = tempo.toSeconds(from);
			const double end = tempo.toSeconds(to);
			if (end > start)
				m_eventDisplay->setLinkedRange(start, end - start);
		}
		else if (const ui::AudioPartEditor* audio = lower->audioPartEditor())
		{
			const auto [from, to] = audio->shownRange();
			if (to > from)
				m_eventDisplay->setLinkedRange(from, to - from);
		}
		m_linkingCursors = linking;
	}

	void AppUi::followEditor(const engine::Json& view)
	{
		const std::string editor = view.at("editor").get<std::string>();
		if (editor != "lower" && editor != "window")
			return; // an in-place editor (ui/inplaceeditor.h)
		const bool open = view.at("open").get<bool>();
		if (open && m_closing.count(editor) != 0)
			return; // on its way from before the user closed it, which the editor.close sent closes
		const bool wasOpen = m_editorViews.value(editor, engine::Json::object()).value("open", false);
		m_editorViews[editor] = view;
		if (editor == "lower")
		{
			// Only opening the view brings the Editor tab to the front: while it's open behind another tab, such as
			// the Mixer, it follows the selection there.
			if (open && !wasOpen && !m_docking.showing("editor"))
				m_docking.open("editor");
			if (!open && wasOpen)
				m_emptyEditorTab = false; // so that the tab shows the selection again, even if it opened in between
			if (m_linkCursors && !linksCursors(view))
				setLinkCursors(false);
			return;
		}
		const bool shown = m_editor.window != 0 && m_shell.find(m_editor.window) != nullptr;
		if (open && m_editor.window != 0 && !shown)
		{
			closeEditor(editor); // the user closed the window before followSelection saw it
			return;
		}
		if (open == shown)
			return;
		m_editor.editor.reset();
		if (shown)
		{
			m_shell.close(m_editor.window);
			m_editor.window = 0;
			return;
		}
		ui::WindowSpec spec;
		spec.title = m_strings.text("editor.window");
		spec.size = {1000, 600};
		spec.bounds = m_docking.bounds("editor");
		spec.hidden = m_hidden;
		ui::Window& window = m_shell.open(spec);
		m_editor.window = window.id();
		const std::filesystem::path file = m_resources / "ui" / "editor.rml";
		Rml::ElementDocument* document = window.context().LoadDocument(file.generic_u8string());
		const Rml::Element* root = document != nullptr ? document->GetElementById("midi-editor") : nullptr;
		if (root == nullptr)
		{
			m_shell.close(m_editor.window);
			m_editor.window = 0;
			logging::error("Cannot load the editor window from {}", file.u8string());
			return;
		}
		document->Show();
		const auto fill = [this](Rml::ElementDocument& loaded)
		{
			Rml::Element* sections = loaded.GetElementById("midi-editor");
			if (sections == nullptr)
				throw std::runtime_error("the editor window has no #midi-editor");
			// Open in Lower Zone opens the Editor tab in the lower zone (reference manual, p. 1198).
			m_editor.editor = std::make_unique<ui::MidiEditor>(m_binding, m_strings, m_projectReads, *sections,
				"window", ui::EditorPart::Editor, [this] { m_docking.open("editor"); });
			m_editor.editor->setPlaybackPosition([this] { return m_engine.playbackPosition(); });
			m_editor.editor->setCommandRunner(
				[this](const std::string& command, Rml::Element* zone)
				{
					ui::Window* window = m_shell.find(m_editor.window);
					m_keys.run(command, engine::Json::object(), window != nullptr ? *window : m_main, zone);
				});
			m_editor.editor->setSampleEditorOpener([this](uint64_t event) { openSampleEditor(event); });
			m_editor.editor->setDrumMapSetup(
				[this]
				{
					m_shell.post(
						[this]
						{
							ui::Window* window = m_shell.find(m_editor.window);
							openDrumMaps(window != nullptr ? *window : m_main);
						});
				});
		};
		fill(*document);
		// Live reload loads the document again: the editor and the menu are made again in the new one.
		ui::ReloadHook& hook = hookReload(
			*document,
			[this, fill](Rml::ElementDocument& loaded)
			{
				m_editor.editor.reset();
				m_windowMenus.erase(m_editor.window);
				fill(loaded);
			},
			[this](Rml::ElementDocument& loaded)
			{
				if (ui::Window* found = m_shell.find(m_editor.window))
					m_windowMenus[found->id()] = std::make_unique<ui::MainMenu>(m_keys, *found, loaded);
			});
		m_docking.attach("editorWindow", *document);
		hook.afterAttach();
		m_windowMenus[window.id()] = std::make_unique<ui::MainMenu>(m_keys, window, *document);
	}

	void AppUi::closeEditor(const std::string& editor)
	{
		if (editor == "window")
		{
			m_editor.editor.reset();
			m_editor.window = 0;
		}
		else
		{
			m_editorViews[editor]["open"] = false; // until editor.changed says so
		}
		// Until the engine answers, an editor.changed with the view open was sent before it closed (#625).
		m_closing.insert(editor);
		m_binding.send("editor.close", {{"editor", editor}},
			[this, editor](const engine::Result& result)
			{
				m_closing.erase(editor);
				if (!result.ok())
					logging::warning("The {} editor didn't close: {}", editor, result.error);
			});
	}

	std::set<uint64_t> AppUi::mixerSelection()
	{
		std::set<uint64_t> channels;
		if (const ui::Mixer* lower = lowerZoneMixer())
			channels = lower->selection();
		for (const MixerWindow& shown : m_mixers)
			if (shown.mixer)
				channels.insert(shown.mixer->selection().begin(), shown.mixer->selection().end());
		return channels;
	}

	void AppUi::tellMixdownSelection()
	{
		std::pair selection{m_trackList ? m_trackList->selection() : std::vector<uint64_t>(), mixerSelection()};
		if (selection == m_mixdownSelection)
			return;
		m_mixdownSelection = std::move(selection);
		for (const ui::Window* window : m_shell.windows())
			for (int i = 0; i < window->context().GetNumDocuments(); ++i)
				if (Rml::Element* dialog = window->context().GetDocument(i)->GetElementById("export-mixdown-dialog"))
					dialog->DispatchEvent("projectselection", {});
	}

	void AppUi::followSelection()
	{
		// The user closed the editor window or the lower zone's editor: Keep Editor Contents goes off with it (p.
		// 1153).
		if (m_editor.window != 0 && m_shell.find(m_editor.window) == nullptr)
			closeEditor("window");
		if (m_sampleEditor.window != 0 && m_shell.find(m_sampleEditor.window) == nullptr)
		{
			m_sampleEditor.quantize.reset();
			m_sampleEditor.editor.reset();
			m_sampleEditor.window = 0;
			m_binding.send("sampleEditor.close");
		}
		const auto open = [this](const char* editor)
		{ return m_editorViews.value(editor, engine::Json::object()).value("open", false); };
		if (open("lower") && m_docking.windowOf("editor") == nullptr && !m_docking.visible("project", "lower"))
			closeEditor("lower");
		// The Editor tab is a fixed tab of the lower zone that shows the project window's selected parts (pp. 87-88,
		// 1153). In front without an open editor, as when the user picks it from the tab bar, shows the lower zone with
		// it or its editor closes (Open in Separate Window, editor.close from another client, a new project), it opens
		// the editor with them, and does again when the selection changes; without a selection it stays empty.
		const bool emptyTab = m_docking.showing("editor") && !open("lower") && m_closing.count("lower") == 0;
		const bool changed = m_eventDisplay && m_eventDisplay->selection() != m_followed;
		if (emptyTab && (!m_emptyEditorTab || changed))
			openLowerIfClosed();
		m_emptyEditorTab = emptyTab;
		if (!changed)
			return;
		// Editor Content Follows Event Selection (p. 1153): the MIDI parts, or else the audio parts, selected in the
		// project window.
		m_followed = m_eventDisplay->selection();
		const std::vector<uint64_t> parts = selectedParts();
		if (parts.empty())
			return;
		for (const char* editor : {"window", "lower"})
			if (open(editor) && !m_editorViews.at(editor).at("keepContents").get<bool>())
				m_binding.send("editor.open", {{"editor", editor}, {"parts", parts}});
	}

	void AppUi::openLowerIfClosed()
	{
		// Asks first: an editor.open on its way, such as the editor window's Open in Lower Zone, which brought the tab
		// forward, comes before the answer, and then the editor keeps its parts.
		m_binding.send("editor.get", {{"editor", "lower"}},
			[this](const engine::Result& result)
			{
				if (!result.ok() || result.value.value("open", false) || !m_docking.showing("editor") ||
					m_closing.count("lower") != 0)
					return;
				if (const std::vector<uint64_t> parts = selectedParts(); !parts.empty())
					m_binding.send("editor.open", {{"editor", "lower"}, {"parts", parts}});
			});
	}

	ui::Mixer* AppUi::toggleMixer(int number)
	{
		MixerWindow& shown = m_mixers.at(static_cast<size_t>(number - 1));
		const bool open = shown.window != 0 && m_shell.find(shown.window) != nullptr;
		shown.mixer.reset();
		if (open)
		{
			m_shell.close(shown.window);
			shown.window = 0;
			m_docking.saveWindows();
			return nullptr;
		}
		ui::WindowSpec spec;
		spec.title = number == 1 ? m_strings.text("mixer.title")
								 : m_strings.text("mixer.titleNumbered", {{"number", std::to_string(number)}});
		spec.size = {1040, 560}; // wide enough for the toolbar's controls, which 1000 dp left no room for (#191)
		spec.bounds = m_docking.bounds("mixer" + std::to_string(number));
		spec.hidden = m_hidden;
		ui::Window& window = m_shell.open(spec);
		shown.window = window.id();
		const std::filesystem::path file = m_resources / "ui" / "mixer.rml";
		Rml::ElementDocument* document = window.context().LoadDocument(file.generic_u8string());
		const Rml::Element* root = document != nullptr ? document->GetElementById("mixer") : nullptr;
		if (root == nullptr)
		{
			m_shell.close(shown.window);
			shown.window = 0;
			throw std::runtime_error("cannot load the mixer window from " + file.u8string());
		}
		document->Show();
		const auto fill = [this, &shown, number](Rml::ElementDocument& loaded)
		{
			Rml::Element* sections = loaded.GetElementById("mixer");
			if (sections == nullptr)
				throw std::runtime_error("the mixer window has no #mixer");
			shown.mixer = std::make_unique<ui::Mixer>(m_binding, m_strings, m_meters, m_docking, *sections,
				"window" + std::to_string(number), ui::MixerKind::Window, mixerActions());
			syncNewMixer(*shown.mixer);
		};
		fill(*document);
		// Live reload loads the document again: the mixer and the menu are made again in the new one.
		ui::ReloadHook& hook = hookReload(
			*document,
			[this, &shown, fill](Rml::ElementDocument& loaded)
			{
				shown.mixer.reset();
				m_windowMenus.erase(shown.window);
				fill(loaded);
			},
			[this, &shown](Rml::ElementDocument& loaded)
			{
				if (ui::Window* found = m_shell.find(shown.window))
					m_windowMenus[found->id()] = std::make_unique<ui::MainMenu>(m_keys, *found, loaded);
			});
		m_docking.attach("mixer" + std::to_string(number), *document);
		hook.afterAttach();
		m_windowMenus[window.id()] = std::make_unique<ui::MainMenu>(m_keys, window, *document);
		m_docking.saveWindows();
		return shown.mixer.get();
	}

	ui::Mixer* AppUi::mixer(int number)
	{
		return m_mixers.at(static_cast<size_t>(number - 1)).mixer.get(); // the step lets go of it once its window goes
	}

	void AppUi::chooseProjectFile(
		const ui::FileDialog& dialog, std::function<void(const std::filesystem::path&)> chosen)
	{
		m_shell.showFileDialog(dialog,
			[this, chosen = std::move(chosen), resets = m_resets](const ui::FileDialogResult& result)
			{
				if (!result.error.empty())
					logging::warning("The file dialog failed: {}", result.error);
				if (!result.files.empty() && resets == m_resets)
					chosen(result.files.front());
			});
	}

	void AppUi::chooseDocumentFile(ui::FileDialog dialog, const std::string& document, const std::string& event)
	{
		dialog.parent = callingWindow().id();
		const bool save = dialog.kind == ui::FileDialogKind::Save;
		m_shell.showFileDialog(dialog,
			[this, save, document, event, id = dialog.parent, extension = "." + dialog.filters.front().extensions](
				const ui::FileDialogResult& result)
			{
				if (!result.error.empty())
					logging::warning("The file dialog failed: {}", result.error);
				const ui::Window* window = m_shell.find(id);
				Rml::ElementDocument* found =
					window != nullptr && !result.files.empty() ? window->context().GetDocument(document) : nullptr;
				if (found == nullptr)
					return;
				std::filesystem::path file = result.files.front();
				if (save && file.extension().empty())
					file += extension;
				found->SetAttribute("file", file.u8string());
				found->DispatchEvent(event, Rml::Dictionary());
			});
	}

	void AppUi::runRemoteCommand(const engine::Event& event)
	{
		const auto command = event.data.at("command").get<std::string>();
		const engine::Json& parameters = event.data.at("parameters");
		try
		{
			m_keys.check(command, parameters);
			if (m_keys.canRun(command, m_main, nullptr))
				m_keys.run(command, parameters, m_main, nullptr);
		}
		catch (const std::exception& error)
		{
			logging::warning("A remote control can't run {}: {}", command, error.what());
		}
	}

	void AppUi::followGenericRemote()
	{
		for (const char* event : {"genericRemote.uiCommand", "controllerSurface.uiCommand"})
			m_genericRemote.push_back(
				m_binding.on(event, [this](const engine::Event& command) { runRemoteCommand(command); }));
		// Pick for MIDI Remote Mapping in a parameter's context menu (reference manual p. 1022).
		m_genericRemote.push_back(m_binding.on("controllerSurface.picked", [this](const engine::Event& event)
			{ m_shell.post([this, target = event.data.at("target")] { openMappingAssistant().pick(target); }); }));
		m_genericRemote.push_back(m_binding.on("genericRemote.autoSelected",
			[this](const engine::Event& event)
			{
				if (m_trackList)
					m_trackList->select({event.data.at("track").get<uint64_t>()});
			}));
	}

	void AppUi::followMackieControl()
	{
		m_mackieControl.push_back(
			m_binding.on("mackieControl.uiCommand", [this](const engine::Event& event) { runRemoteCommand(event); }));
		m_mackieControl.push_back(m_binding.on("mackieControl.selected",
			[this](const engine::Event& event)
			{
				if (m_trackList)
					m_trackList->select({event.data.at("track").get<uint64_t>()});
			}));
	}

	void AppUi::choosePicture(const Rml::Element& from, uint64_t track)
	{
		ui::FileDialog dialog;
		dialog.title = m_strings.text("fileDialog.chooseTrackPicture");
		dialog.filters = {fileFilter("fileDialog.images", "png;jpg;jpeg;svg"), allFilesFilter()};
		dialog.parent = m_main.id();
		for (const ui::Window* window : m_shell.windows())
			if (&window->context() == from.GetContext())
				dialog.parent = window->id(); // the mixer's, e.g. on another monitor
		chooseProjectFile(dialog, [this, track](const std::filesystem::path& file)
			{ m_binding.send("track.set", {{"track", track}, {"picture", file.u8string()}}); });
	}

	void AppUi::watchLockRecord()
	{
		// Lock Record (docs/features/recording.md): a stop or punch out that the engine refused because recording is
		// locked asks whether to do it anyway (lock-record.rml), in the window whose key, button or menu item sent it
		// (#645); the engine's reason says which it was.
		for (const char* command : {"transport.stop", "transport.toggle", "transport.record"})
		{
			m_keys.keepSentFrom(command);
			m_lockRecord.push_back(m_binding.onResult(command,
				[this](const engine::Result& result)
				{
					const ui::WindowId from = m_keys.sentFrom(result.request);
					if (result.ok())
						return;
					const bool punchOut = result.error.find("punch out") != std::string::npos;
					m_binding.send("transport.get", engine::Json::object(),
						[this, punchOut, from](const engine::Result& status)
						{
							ui::Window* window = m_shell.find(from);
							if (status.ok() && status.value.at("lockRecord").get<bool>() &&
								status.value.at("recording").get<bool>())
								openOnce(window != nullptr ? *window : m_main, "lock-record.rml", m_lockRecordDialog,
									{{"action", punchOut ? "punchOut" : "stop"}});
						});
				}));
		}
	}

	void AppUi::addOpenProjectFunction()
	{
		// Opens a project file through the File menu's open path, which asks about unsaved changes first
		// (ProjectFiles::unlessUnsaved): gnubase.ui.openProject{path = file}, which the arranger editor's Open New
		// Projects calls after arranger.flatten wrote the new projects. It runs in the calling document's window.
		m_lua.addFunction("ui.openProject",
			[this](const engine::Json& parameters)
			{
				if (!parameters.is_object() || !parameters.contains("path") || !parameters.at("path").is_string())
					throw std::invalid_argument("ui.openProject needs a table with the file's path");
				for (const auto& item : parameters.items())
					if (item.key() != "path")
						throw std::invalid_argument("ui.openProject takes a path, not " + item.key());
				m_files.openFile(callingWindow(), parameters.at("path").get<std::string>());
				return engine::Json::object();
			});
	}

	void AppUi::addTrackFileCommands()
	{
		const auto selection = [this]
		{ return m_trackList != nullptr ? m_trackList->selection() : std::vector<uint64_t>(); };
		const auto hasSelection = [selection](ui::Window&, Rml::Element*) { return !selection().empty(); };
		// File > Import > Tracks from Project or Track Archive (reference manual pp. 201-205): the file chosen opens in
		// the Import Options dialog, which imports below the first selected track or at the bottom.
		m_keys.add({"file.importTracks",
			"Imports tracks of a project or track archive through the Import Options dialog, below the first selected "
			"track or at the bottom.",
			[this, selection](ui::Window& window, Rml::Element* /*zone*/)
			{
				ui::FileDialog dialog;
				dialog.kind = ui::FileDialogKind::Open;
				dialog.title = m_strings.text("fileDialog.importTracks");
				dialog.filters = {fileFilter("fileDialog.projectFiles", "dawproject"), allFilesFilter()};
				dialog.parent = window.id();
				m_shell.showFileDialog(dialog,
					[this, selection, id = window.id()](const ui::FileDialogResult& chosen)
					{
						if (!chosen.error.empty())
							logging::warning("The file dialog failed: {}", chosen.error);
						ui::Window* parent = m_shell.find(id);
						if (chosen.files.empty() || parent == nullptr)
							return;
						// The selection now: a project.reset while the file dialog was open replaced the one before.
						const std::vector<uint64_t> below = selection();
						openDialog(*parent, "track-import.rml",
							{{"path", chosen.files.front().u8string()},
								{"below", below.empty() ? std::string() : std::to_string(below.front())}});
					});
			}});
		// File > Export > Selected Tracks (reference manual pp. 205-206): a track archive, with copies of the media.
		m_keys.add({"file.exportTracks", "Exports the selected tracks as a track archive.",
			[this, selection](ui::Window& window, Rml::Element* /*zone*/)
			{
				ui::FileDialog dialog;
				dialog.kind = ui::FileDialogKind::Save;
				dialog.title = m_strings.text("fileDialog.exportSelectedTracks");
				dialog.filters = {fileFilter("fileDialog.projectFiles", "dawproject")};
				dialog.location = "Tracks.dawproject";
				dialog.parent = window.id();
				chooseProjectFile(dialog,
					[this, tracks = selection(), id = window.id()](std::filesystem::path file)
					{
						if (file.extension().empty())
							file += ".dawproject";
						m_binding.send("track.export", {{"tracks", tracks}, {"path", file.u8string()}},
							[this, id](const engine::Result& result)
							{
								if (!result.ok())
								{
									m_files.showError(id, result.error);
									return;
								}
								// The tracks left out and the media files missing, both if both (#1736).
								std::string notice;
								if (const std::string left = leftOut(m_strings, result.value); !left.empty())
									notice = left;
								if (const std::string missing = ui::missingMedia(m_strings, result.value);
									!missing.empty())
									notice += (notice.empty() ? "" : " ") + missing;
								if (!notice.empty())
									m_files.showNotice(id, "notices.exportTracks", notice, true);
							});
					});
			}});
		m_keys.enableWhen("file.exportTracks", hasSelection);
		// Track presets (reference manual pp. 199, 238-243): the dialog track-preset.rml for the selected tracks.
		for (const auto& [id, mode, description] :
			{std::tuple{"track.saveTrackPreset", "save", "Saves the sound of the selected tracks as a track preset."},
				std::tuple{"track.loadTrackPreset", "load", "Gives the selected tracks the sound of a track preset."},
				std::tuple{"project.addTrackFromPreset", "add",
					"Adds the tracks of a track preset below the first selected track, or at the bottom."}})
		{
			m_keys.add({id, description,
				[this, selection, mode = std::string(mode)](ui::Window& window, Rml::Element* /*zone*/)
				{
					std::string tracks;
					for (const uint64_t track : selection())
						tracks += (tracks.empty() ? "" : ",") + std::to_string(track);
					openDialog(window, "track-preset.rml", {{"mode", mode}, {"tracks", tracks}});
				}});
			if (std::string(mode) != "add")
				m_keys.enableWhen(id, hasSelection);
		}
	}

	void AppUi::patternPreset(ui::WindowId parent, bool save, const std::string& editor)
	{
		// The editor window's active track, else the lower zone's.
		m_binding.send("editor.get", {{"editor", editor}},
			[this, parent, save, editor](const engine::Result& view)
			{
				if (!view.ok())
					return;
				const engine::Json track = view.value.at("activeTrack");
				if (track == 0)
				{
					if (editor == "window")
						patternPreset(parent, save, "lower");
					return;
				}
				ui::FileDialog dialog;
				dialog.kind = save ? ui::FileDialogKind::Save : ui::FileDialogKind::Open;
				dialog.title = m_strings.text(save ? "fileDialog.savePatternPreset" : "fileDialog.loadPatternPreset");
				dialog.filters = {fileFilter("fileDialog.patternPresets", "patternpreset")};
				dialog.parent = parent;
				chooseProjectFile(dialog,
					[this, save, track](const std::filesystem::path& file)
					{
						m_binding.send(
							save ? "pattern.export" : "pattern.import", {{"track", track}, {"path", file.u8string()}});
					});
			});
	}

	void AppUi::saveDrumMap(ui::WindowId parent, const std::string& editor)
	{
		// The editor window's active track, else the lower zone's.
		m_binding.send("editor.get", {{"editor", editor}},
			[this, parent, editor](const engine::Result& view)
			{
				if (!view.ok())
					return;
				const engine::Json track = view.value.at("activeTrack");
				if (track == 0)
				{
					if (editor == "window")
						saveDrumMap(parent, "lower");
					return;
				}
				m_binding.send("project.get", engine::Json::object(),
					[this, parent, track](const engine::Result& project)
					{
						if (!project.ok())
							return;
						for (const engine::Json& each : project.value.at("tracks"))
							if (each.at("id") == track && each.value("drumMap", uint64_t{0}) != 0)
								chooseDrumMapFile(parent, each.at("drumMap").get<uint64_t>());
					});
			});
	}

	void AppUi::openDrumMaps(ui::Window& window)
	{
		// The editors' views say whose map to show first; the dialog reads them when it opens.
		openOnce(window, "drum-maps.rml", m_drumMaps);
	}

	void AppUi::chooseDrumMapFile(ui::WindowId parent, uint64_t map)
	{
		ui::FileDialog dialog;
		dialog.kind = ui::FileDialogKind::Save;
		dialog.title = m_strings.text("fileDialog.saveDrumMap");
		dialog.filters = {fileFilter("fileDialog.drumMaps", "drm")};
		dialog.parent = parent;
		chooseProjectFile(dialog,
			[this, map](std::filesystem::path file)
			{
				if (file.extension() != ".drm")
					file += ".drm";
				m_binding.send("drumMap.export", {{"map", map}, {"path", file.u8string()}});
			});
	}

	std::shared_ptr<void> AppUi::createAutomationPanel(Rml::Element& element)
	{
		return std::make_shared<ui::AutomationPanel>(m_binding, m_projectReads, m_strings, element,
			[this](const std::string& command) { m_keys.run(command, engine::Json::object(), m_main, nullptr); });
	}

	std::shared_ptr<void> AppUi::createInspector(Rml::Element& element)
	{
		auto inspector = std::make_shared<ui::Inspector>(
			m_binding, m_strings, element,
			[this](uint64_t track) { m_shell.post([this, track] { openChannelSettings(track); }); },
			[this](uint64_t track) { m_shell.post([this, track] { openArticulationMaps(m_main, track); }); },
			[this](uint64_t track, bool project)
			{
				m_shell.post(
					[this, track, project]
					{
						if (project)
							openOnce(m_main, "rule-editor.rml", m_ruleEditor, {{"target", "project"}});
						else
							openOnce(m_main, "rule-editor.rml", m_ruleEditor,
								{{"target", "track"}, {"track", std::to_string(track)}});
					});
			},
			[this] { m_shell.post([this] { openArranger(); }); },
			// A double click on the inspector's panner miniature (reference manual p. 815).
			[this](uint64_t channel) { m_shell.post([this, channel] { openPanner(channel); }); });
		m_inspector = inspector;
		inspector->setAddEffectTrack(
			[this](Rml::Element& from, const std::vector<uint64_t>& selected, int send)
			{
				if (selected.empty())
					return;
				std::string tracks;
				for (const uint64_t track : selected)
					tracks += (tracks.empty() ? "" : ",") + std::to_string(track);
				for (const ui::Window* window : m_shell.windows())
					if (&window->context() == from.GetContext())
						m_shell.post(
							[this, id = window->id(), tracks, send, below = selected.front()]
							{
								if (ui::Window* found = m_shell.find(id))
									openOnce(*found, "add-track.rml", m_addTrack,
										{{"type", "effect"}, {"tracks", tracks}, {"send", std::to_string(send)},
											{"below", std::to_string(below)}});
							});
			});
		inspector->setModulatorActions(modulatorActions());
		inspector->setOpenDevicePanel([this](const std::string& device, const std::string& panel)
			{ m_shell.post([this, device, panel] { openDevicePanel(device, panel); }); });
		inspector->setExtension(
			[this](uint64_t track, const std::string& choice) { chooseTrackExtension(track, choice); });
		inspector->setEditInstrument(
			[this](uint64_t channel) { m_shell.post([this, channel] { editInstrument(channel); }); });
		inspector->setRemoteControlEditor(
			[this](uint64_t slot) { m_shell.post([this, slot] { openRemoteControlEditor(slot); }); });
		inspector->setInputAssignmentFile([this](uint64_t track, bool save) { chooseInputAssignment(track, save); });
		// Show Automated QC Assignments (reference manual pp. 1012-1013) opens automation tracks in the project window.
		inspector->setShowAutomation(
			[this](uint64_t track, const std::vector<engine::Json>& targets)
			{
				m_shell.post(
					[this, track, targets]
					{
						if (m_eventDisplay)
							m_eventDisplay->showAutomationTargets(track, targets);
					});
			});
		// Freeze Channel in the inspector (reference manual pp. 220, 991-993): the track list opens the freeze or
		// unfreeze options for the shown track in the project window, later in the step.
		inspector->setFreezeChannel(
			[this](uint64_t track)
			{
				m_shell.post(
					[this, track]
					{
						if (m_trackList)
							m_trackList->freezeChannelSettings(nullptr, track);
					});
			});
		// In a window of its own, the Choose Track Color pane needs a menu in its document (#2026).
		Rml::ElementDocument* document = element.GetOwnerDocument();
		if (document == nullptr || !document->HasAttribute("panel"))
			return {inspector};
		auto colors = std::make_shared<ui::ColorMenu>([this] { return m_eventDisplay.get(); },
			[this] { return m_trackList.get(); }, m_binding, m_strings, *document);
		return {std::make_shared<std::pair<std::shared_ptr<ui::Inspector>, std::shared_ptr<ui::ColorMenu>>>(
			std::move(inspector), std::move(colors))};
	}

	void AppUi::chooseInputAssignment(uint64_t track, bool save)
	{
		const ui::Window* window = m_docking.windowOf("inspector");
		ui::FileDialog dialog;
		dialog.kind = save ? ui::FileDialogKind::Save : ui::FileDialogKind::Open;
		dialog.title = m_strings.text(save ? "fileDialog.saveInputAssignment" : "fileDialog.loadInputAssignment");
		dialog.filters = {fileFilter("fileDialog.inputAssignments", "neinput")};
		dialog.parent = window != nullptr ? window->id() : m_main.id();
		chooseProjectFile(dialog,
			[this, track, save](std::filesystem::path file)
			{
				if (save && file.extension() != ".neinput")
					file += ".neinput";
				m_binding.send(save ? "noteExpression.saveInputs" : "noteExpression.loadInputs",
					{{"track", track}, {"path", file.u8string()}});
			});
	}

	void AppUi::openMissingFiles(ui::Window& window)
	{
		// It lists the open project's media: it closes with it.
		m_projectDialogs.push_back(openOnce(window, "missing-files.rml", m_missingFiles).GetObserverPtr());
	}

	void AppUi::showMissingFiles()
	{
		m_binding.send("pool.get", engine::Json::object(),
			[this](const engine::Result& result)
			{
				if (result.ok() && !result.value.at("missingMedia").empty())
					openMissingFiles(m_main);
			});
	}

	void AppUi::exportFile(ui::Window& window, const std::string& title, const ui::FileFilter& filter,
		const std::string& name, const std::string& command, const std::string& notice)
	{
		ui::FileDialog dialog;
		dialog.kind = ui::FileDialogKind::Save;
		dialog.title = title;
		dialog.filters = {filter};
		dialog.location = name;
		dialog.parent = window.id();
		m_shell.showFileDialog(dialog,
			[this, id = window.id(), extension = "." + filter.extensions, command, notice](
				const ui::FileDialogResult& result)
			{
				if (!result.error.empty())
					logging::warning("The file dialog failed: {}", result.error);
				if (result.files.empty())
					return;
				std::filesystem::path file = result.files.front();
				if (file.extension().empty())
					file += extension;
				m_binding.send(command, {{"path", file.u8string()}},
					[this, id, notice](const engine::Result& written)
					{
						if (!written.ok())
							m_files.showNotice(id, notice, written.error);
					});
			});
	}

	void AppUi::showMissingPorts()
	{
		Rml::Context& context = m_main.context();
		m_askPortsLater = m_files.startScreenComing();
		for (int i = 0; i < context.GetNumDocuments(); ++i)
			m_askPortsLater =
				m_askPortsLater || text::endsWith(context.GetDocument(i)->GetSourceURL(), "start-screen.rml");
		if (m_askPortsLater || m_audioStandsIn)
			return;
		m_binding.send("audio.ports", engine::Json::object(),
			[this](const engine::Result& result)
			{
				// As the app starts, audio.get says only now that a fallback stands in.
				if (!result.ok() || m_audioStandsIn)
					return;
				const engine::Json& missing = result.value.at("missing");
				if (std::none_of(missing.begin(), missing.end(), [&result](const engine::Json& port)
						{ return !result.value.at(port.at("direction") == "input" ? "inputs" : "outputs").empty(); }))
					return;
				// It lists the open project's busses: it closes with it.
				m_projectDialogs.push_back(openOnce(m_main, "missing-ports.rml", m_missingPorts).GetObserverPtr());
			});
	}

	void AppUi::followAudioDevice(const engine::Json& status)
	{
		const bool stoodIn = m_audioStandsIn;
		m_audioStandsIn = status.at("lost").is_object() || status.at("failed").is_object();
		std::string device;
		if (const engine::Json& now = status.at("device"); now.is_object())
			device =
				engine::Json{now.at("backend"), now.at("id"), now.at("inputChannels"), now.at("outputChannels")}.dump();
		// The user can also keep the fallback as the device, which held the dialog back until then.
		const bool changed = (m_audioDevice.has_value() && *m_audioDevice != device) || (stoodIn && !m_audioStandsIn);
		m_audioDevice = device;
		if (!changed)
			return;
		if (auto* open = dynamic_cast<Rml::ElementDocument*>(m_missingPorts.get());
			open != nullptr && open->GetParentNode() != nullptr)
			open->Close(); // it lists the ports of the device before
		showMissingPorts();
	}

	void AppUi::chooseMissingPath(uint64_t media, const std::string& name)
	{
		auto* document = dynamic_cast<Rml::ElementDocument*>(m_missingFiles.get());
		if (document == nullptr)
			return;
		ui::FileDialog dialog;
		if (media == 0)
		{
			dialog.kind = ui::FileDialogKind::Folder;
			dialog.title = m_strings.text("missingFiles.folderTitle");
		}
		else
		{
			dialog.title = m_strings.text("missingFiles.fileTitle", {{"name", name}});
			dialog.filters = {
				fileFilter("fileDialog.audioFiles", "wav;w64;rf64;bwf;aif;aiff;aifc;flac;ogg;mp3"), allFilesFilter()};
		}
		dialog.parent = m_main.id();
		for (const ui::Window* window : m_shell.windows())
			if (&window->context() == document->GetContext())
				dialog.parent = window->id();
		// Not chooseProjectFile: it only logs why the OS's dialog failed, while this dialog shows it.
		m_shell.showFileDialog(dialog,
			[this, media, asked = document, resets = m_resets](const ui::FileDialogResult& result)
			{
				if (!result.error.empty())
					logging::warning("The file dialog failed: {}", result.error);
				if (resets != m_resets || asked != m_missingFiles.get() || asked->GetParentNode() == nullptr ||
					(result.error.empty() && result.files.empty()))
					return;
				Rml::Dictionary chosen;
				chosen["media"] = Rml::Variant(std::to_string(media));
				chosen["error"] = Rml::Variant(result.error);
				chosen["path"] = Rml::Variant(result.files.empty() ? std::string() : result.files.front().u8string());
				asked->DispatchEvent("pathchosen", chosen);
			});
	}

	void AppUi::reportInPool(const std::string& command, const engine::Result& result)
	{
		if (!m_docking.showing("pool") || m_docking.windowOf("pool") != nullptr)
			m_docking.open("pool");
		if (const std::shared_ptr<ui::PoolPanel> pool = m_pool.lock())
			pool->report(command, result);
	}

	void AppUi::addAudioConnections()
	{
		m_keys.add({"window.audioConnections", "Opens the settings window on the input and output bus connections.",
			[this](ui::Window& /*window*/, Rml::Element*) { openSettings("audioConnections"); }});
		m_keys.bind({"F4", "window.audioConnections"});
		for (const bool input : {true, false})
			m_keys.add({input ? "bus.addInput" : "bus.addOutput", "Opens the Add Bus dialog.",
				[this, input](ui::Window& window, Rml::Element*)
				{ openOnce(window, "add-bus.rml", m_addBus, {{"direction", input ? "input" : "output"}}); }});
		for (const bool group : {true, false})
			m_keys.add({group ? "bus.addGroup" : "bus.addEffect", "Opens Add Track for a group or effect channel.",
				[this, group](ui::Window& window, Rml::Element*)
				{ openOnce(window, "add-track.rml", m_addTrack, {{"type", group ? "group" : "effect"}}); }});
		m_lua.addFunction("ui.addChildBus",
			[this](const engine::Json& parameters)
			{
				openOnce(callingWindow(), "add-bus.rml", m_addBus,
					{{"parent", std::to_string(parameters.at("parent").get<uint64_t>())}});
				return engine::Json::object();
			});
		// Add External Effect and Add External Instrument share the dialog: the direction tells it which device.
		const auto addExternal = [this](const std::string& direction, const engine::Json& parameters)
		{
			std::vector<std::pair<std::string, std::string>> attributes = {{"direction", direction}};
			if (const auto name = parameters.find("name"); name != parameters.end())
				attributes.emplace_back("name", name->get<std::string>());
			openOnce(callingWindow(), "add-bus.rml", m_addBus, attributes);
			return engine::Json::object();
		};
		m_lua.addFunction("ui.addExternalEffect",
			[addExternal](const engine::Json& parameters) { return addExternal("external", parameters); });
		m_lua.addFunction("ui.addExternalInstrument",
			[addExternal](const engine::Json& parameters) { return addExternal("instrument", parameters); });
		// Create Device (reference manual pp. 38, 46): a MIDI device for the external effect or instrument named, or,
		// without one, for the one that the Add dialog adds.
		m_lua.addFunction("ui.createMidiDevice",
			[this](const engine::Json& parameters)
			{
				std::vector<std::pair<std::string, std::string>> attributes;
				for (const char* target : {"effect", "instrument"})
					if (const auto name = parameters.find(target); name != parameters.end())
						attributes.emplace_back(target, name->get<std::string>());
				openOnce(callingWindow(), "create-midi-device.rml", m_createMidiDevice, attributes);
				return engine::Json::object();
			});
		m_lua.addFunction("ui.connectionOutputs",
			[this](const engine::Json& project)
			{
				engine::Json choices = engine::Json::object();
				for (const auto& track : project.at("tracks"))
					if (track.at("type") == "group" || track.at("type") == "effect")
					{
						const uint64_t channel = track.at("channel").get<uint64_t>();
						engine::Json options = engine::Json::array();
						for (const auto& [value, text] : ui::outputChoices(project, "group", channel, m_strings))
							if (!ui::routesTo(
									project, ui::routeFields(value).at("destination").get<uint64_t>(), channel))
							{
								const bool fixed = value == "0";
								options.push_back({{"value", value},
									{"text", fixed ? m_strings.text("audioConnections.noBus") : text},
									{"userData", !fixed}});
							}
						choices[std::to_string(channel)] = std::move(options);
					}
				return choices;
			});
		// Lua commands dispatch engine events synchronously. Rebuilding the rows from one of those events would
		// destroy a text field while it still handles Return, or a select while it handles its selection.
		m_lua.addFunction("ui.refreshConnections",
			[this](const engine::Json&)
			{
				m_shell.post(
					[open = m_audioConnections]
					{
						if (open && open->GetParentNode() != nullptr)
							open->DispatchEvent("connectionsrefresh", Rml::Dictionary());
					});
				return engine::Json::object();
			});
		// User Interface Scaling (reference manual p. 565) of a window that shows an instrument's panel.
		m_lua.addFunction("ui.scaleWindow",
			[this](const engine::Json& parameters)
			{
				m_shell.post(
					[this, window = parameters.at("window").get<ui::WindowId>(),
						scale = parameters.at("scale").get<float>()] { m_shell.setContentScale(window, scale); });
				return engine::Json::object();
			});
		// The same for an external instrument's panel (#1867), whose drags change a setting: one change for each frame.
		m_lua.addFunction("ui.refreshInstrumentPanel",
			[this](const engine::Json& parameters)
			{
				m_shell.post(
					[this, window = parameters.at("window").get<ui::WindowId>()]
					{
						for (const auto& [id, document] : instrumentPanels())
							if (id == window)
								document->DispatchEvent("panelrefresh", Rml::Dictionary());
					});
				return engine::Json::object();
			});
	}

	void AppUi::addMetronomeSetup()
	{
		m_keys.add({"window.metronomeSetup", "Opens the metronome setup dialog for click destinations and count-in.",
			[this](ui::Window& window, Rml::Element* /*zone*/)
			{ openOnce(window, "metronome-setup.rml", m_metronomeSetup); }});
		m_lua.addFunction("ui.chooseMetronomeSample",
			[this](const engine::Json& parameters)
			{
				const int accent = parameters.value("accent", 0);
				if (accent < 1 || accent > 4)
					throw std::invalid_argument("a click accent is from 1 to 4");
				Rml::Element* field = m_metronomeSetup
					? m_metronomeSetup->GetElementById("click-sample-" + std::to_string(accent))
					: nullptr;
				if (field == nullptr)
					return engine::Json::object();
				ui::FileDialog dialog;
				dialog.title = m_strings.text("metronomeSetup.chooseSound");
				dialog.filters = {
					fileFilter("fileDialog.audioFiles", "wav;w64;rf64;bwf;aif;aiff;aifc;flac;ogg;mp3;m4a;aac;mp4"),
					allFilesFilter()};
				dialog.parent = m_main.id();
				for (const ui::Window* window : m_shell.windows())
					if (&window->context() == field->GetContext())
						dialog.parent = window->id();
				dialog.location = std::filesystem::u8path(field->GetAttribute<std::string>("value", ""));
				chooseProjectFile(dialog,
					[field = field->GetObserverPtr()](const std::filesystem::path& file)
					{
						if (field && field->GetOwnerDocument() != nullptr &&
							field->GetOwnerDocument()->GetParentNode() != nullptr)
						{
							field->SetAttribute("value", file.u8string());
							field->DispatchEvent(Rml::EventId::Change, {});
						}
					});
				return engine::Json::object();
			});
	}

	Rml::ElementDocument& AppUi::openOnce(ui::Window& window, const char* name, Rml::ObserverPtr<Rml::Element>& open,
		const std::vector<std::pair<std::string, std::string>>& attributes)
	{
		// One dialog: a second document would share the first one's table in the UI's Lua. A closed document has left
		// its context, until the context releases it.
		auto* document = dynamic_cast<Rml::ElementDocument*>(open.get());
		if (document != nullptr && document->GetParentNode() != nullptr)
		{
			document->PullToFront(); // no Show: its show event would load the dialog again, over what was typed
			// Its window may be behind the one it was asked for in, or minimized (#2962).
			for (const ui::Window* shown : m_shell.windows())
				if (&shown->context() == document->GetContext())
					m_shell.raise(shown->id());
			return *document;
		}
		Rml::ElementDocument& opened = openDialog(window, name, attributes);
		open = opened.GetObserverPtr();
		return opened;
	}

	void AppUi::showMidiRemoteEditor(const std::string& surface)
	{
		m_docking.open("midiRemote");
		if (const std::shared_ptr<ui::MidiRemotePanel> panel = m_midiRemotePanel.lock())
		{
			panel->editSurface(surface);
			return;
		}
		m_shell.post(
			[this, surface]
			{
				m_docking.open("midiRemote");
				if (const std::shared_ptr<ui::MidiRemotePanel> panel = m_midiRemotePanel.lock())
					panel->editSurface(surface);
			});
	}

	void AppUi::importMidiRemoteScript()
	{
		const auto showError = [this](const std::string& error)
		{
			if (auto* document = dynamic_cast<Rml::ElementDocument*>(m_addMidiSurface.get()))
				if (Rml::Element* message = document->GetElementById("add-surface-error"))
					message->SetInnerRML(Rml::StringUtilities::EncodeRml(error));
		};
		ui::FileDialog dialog;
		dialog.title = m_strings.text("addMidiSurface.importScript");
		dialog.filters = {fileFilter("fileDialog.controllerScripts", "lua"), allFilesFilter()};
		dialog.parent = callingWindow().id();
		m_shell.showFileDialog(dialog,
			[this, showError](const ui::FileDialogResult& result)
			{
				if (!result.error.empty())
				{
					logging::warning("The file dialog failed: {}", result.error);
					showError(result.error);
					return;
				}
				if (result.files.empty())
					return;
				m_binding.send("controllerSurface.importScript", {{"path", result.files.front().u8string()}},
					[this, showError](const engine::Result& read)
					{
						if (!read.ok())
						{
							logging::warning("A controller script can't be imported: {}", read.error);
							showError(read.error);
							return;
						}
						if (auto* document = dynamic_cast<Rml::ElementDocument*>(m_addMidiSurface.get()))
							document->Close();
					});
			});
	}

	void AppUi::openAutoFades(ui::Window& window, uint64_t track)
	{
		// Its Lua reads the track when it shows.
		std::vector<std::pair<std::string, std::string>> attributes;
		if (track != 0)
			attributes.emplace_back("track", std::to_string(track));
		openOnce(window, "auto-fades.rml", m_autoFades, attributes);
	}

	ui::Window& AppUi::callingWindow()
	{
		// The nearest local "document" up the stack of the Lua that called, if it is one of RmlUi's documents: event
		// handlers (onclick, onshow) have one, and functions they call with it. Only in the current run: Lua that a
		// gnubase function runs, such as the script console's prompt (ui.runLua) or a script (ui.command), runs on
		// the same stack above the handler that started it, but runs in the main window.
		lua_State* state = m_lua.caller();
		lua_Debug frame{};
		for (int level = 1; state != nullptr && lua_getstack(state, level, &frame) != 0 &&
			!scripting::Runtime::isGnubaseCall(state, frame);
			++level)
			for (int local = 1;; ++local)
			{
				const char* name = lua_getlocal(state, &frame, local);
				if (name == nullptr)
					break;
				auto* const* document = std::string_view(name) == "document"
					? static_cast<Rml::ElementDocument**>(luaL_testudata(state, -1, "Document"))
					: nullptr;
				lua_pop(state, 1);
				if (document == nullptr || *document == nullptr)
					continue;
				// A floating strip's window (#1322), all of them the project window's, is too small for the dialogs
				// its fields open, such as the status line's Project Setup: they open in the project window.
				if ((*document)->HasAttribute("strip"))
					return m_main;
				for (ui::Window* window : m_shell.windows())
					if (&window->context() == (*document)->GetContext())
						return *window;
			}
		return m_main;
	}

	Rml::ElementDocument& AppUi::openDialog(
		ui::Window& window, const char* name, const std::vector<std::pair<std::string, std::string>>& attributes)
	{
		const std::filesystem::path file = m_resources / "ui" / name;
		Rml::ElementDocument* document = window.context().LoadDocument(file.generic_u8string());
		if (document == nullptr)
			throw std::runtime_error("cannot load the dialog " + file.u8string());
		// The attributes with ids of the project's objects. The articulation map setup follows project.reset itself,
		// dropping its track.
		constexpr std::array<std::string_view, 9> ids = {
			"below", "clips", "destination", "events", "notes", "parts", "send", "track", "tracks"};
		bool forObjects = false;
		for (const auto& [attribute, value] : attributes)
		{
			document->SetAttribute(attribute, value);
			forObjects = forObjects ||
				(!value.empty() && std::find(ids.begin(), ids.end(), attribute) != ids.end() &&
					std::string_view(name) != "articulation-maps.rml");
		}
		if (forObjects)
		{
			m_projectDialogs.erase(std::remove_if(m_projectDialogs.begin(), m_projectDialogs.end(),
									   [](const Rml::ObserverPtr<Rml::Element>& open) { return !open; }),
				m_projectDialogs.end());
			m_projectDialogs.push_back(document->GetObserverPtr());
		}
		document->Show(Rml::ModalFlag::Modal);
		return *document;
	}

	void AppUi::askExtensionBounce()
	{
		ProcessTarget events{std::exchange(m_leftExtension, {}), {}, {}, {}};
		Rml::ElementDocument& dialog = openOnce(m_main, "bounce-extension.rml", m_bounceQuestion);
		m_bounceYes = std::make_unique<DialogAnswer>(
			dialog, "yes", [this, events] { makeExtensionsPermanent(m_main.id(), events); });
		m_bounceNo = std::make_unique<DialogAnswer>(
			dialog, "no", [this, events = std::move(events)] { changeExtensions(m_main, events, ""); });
	}

	void AppUi::openRepeatEvents(ui::Window& window, Rml::Element& zone)
	{
		Rml::ElementDocument& dialog = openOnce(window, "repeat-events.rml", m_repeatEvents);
		// The events of a part have no shared copies.
		if (Rml::Element* shared = dialog.GetElementById("repeat-shared-row"))
			shared->SetClass("hidden", true);
		m_repeatEventsListener = std::make_unique<DialogAnswer>(dialog, "ok",
			[this, zone = zone.GetObserverPtr()]
			{
				const Rml::Element* count = m_repeatEvents ? m_repeatEvents->QuerySelector("#repeat-count") : nullptr;
				const auto copies = std::lround(count != nullptr ? count->GetAttribute<float>("value", 1.0F) : 1.0F);
				if (ui::KeyEditor* keys = keyEditorOf(zone.get()))
					keys->repeatSelected(copies);
				else if (ui::ListEditor* list = listEditorOf(zone.get()))
					list->repeatSelected(copies);
			});
	}

	void AppUi::runProjectCommand(const std::string& id, ui::Window& window, Rml::Element* zone)
	{
		if (runAudioFunction(id, window, zone))
			return;
		if (window.id() == m_sampleEditor.window && m_sampleEditor.editor && ui::SampleEditor::isProcessCommand(id))
		{
			m_sampleEditor.editor->process(id.substr(5));
			return;
		}
		if (id == "edit.linkProjectCursors")
		{
			toggleLinkCursors();
			return;
		}
		if (const std::optional<EditorCommand> command = editorCommand(id, window, zone))
		{
			if (command->enabled)
				command->run();
			return;
		}
		// In the pool, Delete removes its selected clips and folders, never the project's events (#2885).
		if (id == "edit.delete" && poolAudioTarget(window, zone))
		{
			if (const auto pool = m_pool.lock())
				pool->removeSelected();
			return;
		}
		if (id == "midi.calculateTempo")
		{
			if (m_eventDisplay)
				m_eventDisplay->calculateTempo(midiTargetParts(window, zone), window.context());
			return;
		}
		// Delete in an editor removes what is selected there (#3004), never the project window's selection: in the
		// editor window, the lower zone's editor or an in-place editor.
		if (id == "edit.delete")
		{
			if (ui::MidiEditor* editor = midiEditorOf(window, zone))
			{
				editor->removeSelected(zone);
				return;
			}
			if (ui::KeyEditor* keys = keyEditorOf(zone))
			{
				keys->removeSelected(zone);
				return;
			}
		}
		// Delete removes the selected markers, tempo, time signature, arranger, chord or scale events, which the
		// project window selects instead of events.
		if (id == "edit.delete" && m_markerLines && m_markerLines->removeSelected())
			return;
		if (id == "edit.delete" && m_tempoLane && m_tempoLane->curve().removeSelected())
			return;
		if (id == "edit.delete" && m_signatureLane && m_signatureLane->row().removeSelected())
			return;
		for (ui::GlobalEventLane* lane : {m_arrangerLane.get(), m_chordLane.get(), m_scaleLane.get()})
			if (id == "edit.delete" && lane != nullptr && lane->removeSelected())
				return;
		// Cut, Copy, Paste, Mute and Unmute act on the selected notes of the focused key editor, drum editor or
		// in-place editor (reference manual pp. 1133, 1139, 1156, 1189, 1243), and Cut, Copy and Paste on its focused
		// controller lane (p. 1160, #2866), before the project window's selected events.
		if (id == "edit.cut" || id == "edit.copy" || id == "edit.paste")
			if (ui::KeyEditor* keys = keyEditorOf(zone))
			{
				if (id == "edit.cut")
					keys->cutSelected(zone);
				else if (id == "edit.copy")
					keys->copySelected(zone);
				else
					keys->paste(zone);
				return;
			}
		if (id == "edit.mute" || id == "edit.unmute")
			if (ui::KeyEditor* keys = keyEditorOf(zone))
			{
				keys->setMute(id == "edit.mute");
				return;
			}
		if (id == "view.autoScroll")
		{
			if (ui::TempoEditor* tempo = tempoEditorIn(window))
			{
				tempo->toggleAutoScroll();
				return;
			}
			if (ui::KeyEditor* keys = keyEditorOf(zone); keys != nullptr && keys->hasRuler())
			{
				keys->toggleAutoScroll();
				return;
			}
			if (ui::AudioPartEditor* audio = audioPartEditorOf(zone))
			{
				audio->toggleAutoScroll();
				return;
			}
		}
		// The nudge commands act on the focused audio part editor's selected events.
		if (const std::optional<std::string> action = ui::AudioPartEditor::nudgeAction(id))
			if (ui::AudioPartEditor* audio = audioPartEditorOf(zone))
			{
				audio->nudge(*action);
				return;
			}
		// The vertical zoom commands make the focused audio part editor's lanes taller or lower.
		if (const std::optional<std::string> action = ui::AudioPartEditor::zoomVerticalAction(id))
			if (ui::AudioPartEditor* audio = audioPartEditorOf(zone))
			{
				audio->zoom(*action);
				return;
			}
		// The zoom commands zoom the focused sample editor's or audio part editor's time axis.
		if (const std::optional<std::string> action = ui::AudioPartEditor::zoomAction(id))
		{
			if (window.id() == m_sampleEditor.window && m_sampleEditor.editor)
			{
				m_sampleEditor.editor->zoomAction(*action);
				return;
			}
			if (ui::TempoEditor* tempo = tempoEditorIn(window))
			{
				tempo->zoom(*action);
				return;
			}
			if (ui::AudioPartEditor* audio = audioPartEditorOf(zone))
			{
				audio->zoom(*action);
				return;
			}
		}
		if (m_eventDisplay)
			m_eventDisplay->actions().at(id)();
	}

	ui::TempoEditor* AppUi::tempoEditorIn(const ui::Window& window)
	{
		return window.id() == m_tempoWindow ? tempoEditor() : nullptr;
	}

	bool AppUi::projectCommandEnabled(const std::string& id, ui::Window& window, Rml::Element* zone)
	{
		if (id == "edit.linkProjectCursors")
		{
			const ui::MidiEditor* lower = lowerZoneEditor();
			return lower != nullptr && linksCursors(lower->view());
		}
		if ((id == "audio.detectSilence" || id == "audio.spectrumAnalyzer" || id == "audio.statistics") &&
			poolAudioTarget(window, zone))
		{
			const auto pool = m_pool.lock();
			return pool && !pool->analysisClips().empty();
		}
		if (window.id() == m_sampleEditor.window && m_sampleEditor.editor && ui::SampleEditor::isProcessCommand(id))
			return m_sampleEditor.editor->canProcess();
		if (const std::optional<EditorCommand> command = editorCommand(id, window, zone))
			return command->enabled;
		if (id == "edit.delete" && poolAudioTarget(window, zone))
		{
			const auto pool = m_pool.lock();
			return pool && pool->canRemove();
		}
		if (id == "midi.calculateTempo")
			return !midiTargetParts(window, zone).empty();
		if (id == "edit.delete")
		{
			if (const ui::MidiEditor* editor = midiEditorOf(window, zone))
				return editor->canRemove(zone);
			if (const ui::KeyEditor* keys = keyEditorOf(zone))
				return keys->canRemove(zone);
		}
		// A focused key editor with a selection enables Cut, Copy, Mute and Unmute for its notes (#2342), and Paste
		// with notes on the clipboard and an editable part at the project cursor; a focused controller lane Cut, Copy
		// and Paste for its events (#2866); the project window's selected events otherwise.
		if (id == "edit.cut" || id == "edit.copy")
			if (const ui::KeyEditor* keys = keyEditorOf(zone))
				return keys->canCopy(zone);
		if (id == "edit.mute" || id == "edit.unmute")
			if (const ui::KeyEditor* keys = keyEditorOf(zone))
				return keys->hasSelection();
		if (id == "edit.paste")
			if (const ui::KeyEditor* keys = keyEditorOf(zone))
				return keys->canPaste(zone);
		if (const std::optional<std::string> action = ui::AudioPartEditor::nudgeAction(id))
			if (const ui::AudioPartEditor* audio = audioPartEditorOf(zone))
				return audio->canNudge(*action);
		if (const std::optional<std::string> action = ui::AudioPartEditor::zoomVerticalAction(id))
			if (const ui::AudioPartEditor* audio = audioPartEditorOf(zone))
				return audio->canZoom(*action);
		if (const std::optional<std::string> action = ui::AudioPartEditor::zoomAction(id))
		{
			if (window.id() == m_sampleEditor.window && m_sampleEditor.editor)
				return m_sampleEditor.editor->canZoom(*action);
			if (tempoEditorIn(window) != nullptr)
				return ui::TempoEditor::canZoom(*action);
			if (const ui::AudioPartEditor* audio = audioPartEditorOf(zone))
				return audio->canZoom(*action);
		}
		return m_eventDisplay != nullptr && m_eventDisplay->canRun(id);
	}

	bool AppUi::runAudioFunction(const std::string& command, ui::Window& window, Rml::Element* zone)
	{
		const char* file = nullptr;
		if (command == "audio.detectSilence")
			file = "detect-silence.rml";
		else if (command == "audio.spectrumAnalyzer")
			file = "spectrum-analyzer.rml";
		else if (command == "audio.statistics")
			file = "statistics.rml";
		if (file == nullptr)
			return false;
		if (poolAudioTarget(window, zone))
		{
			if (const auto pool = m_pool.lock(); pool && !pool->analysisClips().empty())
				openAudioFunction(file, false, pool->analysisClips());
		}
		else
		{
			openAudioFunction(file, window.id() == m_sampleEditor.window);
		}
		return true;
	}

	// Project > Convert Tracks (reference manual pp. 209-212, docs/features/multichannel-tracks.md): the two
	// dialogs that split multichannel tracks into mono ones and merge mono tracks into multichannel ones.
	void AppUi::addConvertTracks()
	{
		m_keys.add(
			{"project.convertSplitToMono", "Opens the dialog that splits multichannel audio tracks into mono tracks.",
				[this](ui::Window& window, Rml::Element* /*zone*/)
				{ openOnce(window, "split-to-mono.rml", m_splitToMono); }});
		m_keys.add({"project.convertMergeToMultiChannel",
			"Opens the dialog that merges mono audio tracks into multichannel tracks.",
			[this](ui::Window& window, Rml::Element* /*zone*/)
			{ openOnce(window, "merge-to-multichannel.rml", m_mergeToMultiChannel); }});
		// Each waits for an audio track it can convert: one with more than one channel to split, one mono one to
		// merge, neither frozen.
		const auto convertible = [this](bool mono)
		{
			if (m_eventDisplay == nullptr || !m_eventDisplay->project().is_object())
				return false;
			const engine::Json& project = m_eventDisplay->project();
			std::map<uint64_t, int> channels; // a channel's count
			for (const engine::Json& channel : project.at("channels"))
				channels[channel.at("id").get<uint64_t>()] = channel.at("channels").get<int>();
			for (const engine::Json& track : project.at("tracks"))
				if (track.at("type") == "audio" && track.at("channel") != 0 &&
					track.value("frozen", engine::Json()).is_null())
				{
					const auto found = channels.find(track.at("channel").get<uint64_t>());
					if (found != channels.end() && (mono ? found->second == 1 : found->second > 1))
						return true;
				}
			return false;
		};
		m_keys.enableWhen(
			"project.convertSplitToMono", [convertible](ui::Window&, Rml::Element*) { return convertible(false); });
		m_keys.enableWhen("project.convertMergeToMultiChannel",
			[convertible](ui::Window&, Rml::Element*) { return convertible(true); });
		// Runs an engine command once the user agreed to discard the project's unsaved changes, as File > New Project
		// asks first: gnubase.ui.commandUnlessUnsaved{command = "track.splitToMono", parameters = {...}}. The Convert
		// Tracks dialogs call it for Create New Project, whose command replaces the open project, so that unsaved
		// edits aren't lost without a question; Cancel runs nothing. It runs in the calling document's window.
		m_lua.addFunction("ui.commandUnlessUnsaved",
			[this](const engine::Json& parameters)
			{
				if (!parameters.is_object() || !parameters.contains("command") || !parameters.at("command").is_string())
					throw std::invalid_argument(
						"ui.commandUnlessUnsaved needs a table with a command, the name of an engine command");
				for (const auto& item : parameters.items())
					if (item.key() != "command" && item.key() != "parameters")
						throw std::invalid_argument(
							"ui.commandUnlessUnsaved takes a command and its parameters, not " + item.key());
				m_files.commandUnlessUnsaved(callingWindow(), parameters.at("command").get<std::string>(),
					parameters.value("parameters", engine::Json::object()));
				return engine::Json::object();
			});
	}

	void AppUi::addAudioFunctions()
	{
		m_keys.add({"audio.divideAtHitpoints", "Divides the selected folder's audio events at hitpoints.",
			[this](ui::Window&, Rml::Element*)
			{
				if (m_trackList && m_trackList->selection().size() == 1)
					m_binding.send("track.divideAtHitpoints", {{"track", m_trackList->selection().front()}},
						[this](const engine::Result& result)
						{
							if (!result.ok() && m_eventDisplay)
								m_eventDisplay->showRefusal(result.error);
						});
			}});
		m_keys.enableWhen("audio.divideAtHitpoints",
			[this](ui::Window&, Rml::Element*)
			{
				if (!m_trackList || !m_eventDisplay || m_trackList->selection().size() != 1)
					return false;
				for (const auto& track : m_eventDisplay->project().at("tracks"))
					if (track.at("id") == m_trackList->selection().front())
						return track.at("type") == "folder" && track.value("groupEditing", false);
				return false;
			});
		// Locating to hitpoints in the project window (p. 641): of the audio events on the first selected track.
		for (const bool next : {true, false})
		{
			const char* id = next ? "locate.nextHitpoint" : "locate.previousHitpoint";
			m_keys.add({id,
				next ? "Moves the project cursor to the next hitpoint of the selected track's audio events."
					 : "Moves the project cursor to the previous hitpoint of the selected track's audio events.",
				[this, next](ui::Window&, Rml::Element*)
				{
					if (m_trackList && !m_trackList->selection().empty())
						m_binding.send(next ? "track.locateNextHitpoint" : "track.locatePreviousHitpoint",
							{{"track", m_trackList->selection().front()}});
				}});
			m_keys.enableWhen(
				id, [this](ui::Window&, Rml::Element*) { return m_trackList && !m_trackList->selection().empty(); });
			m_keys.bind({next ? "Alt+N" : "Alt+B", id, engine::Json::object(), "project"});
		}
	}

	// Show Sampler, and the sampler panel's zoom (p. 717) on the project window's zoom keys while the panel has the
	// focus.
	void AppUi::addSamplerKeys()
	{
		m_keys.add({"window.sampler", "Shows the sampler panel, which edits the selected sampler track.",
			[this](ui::Window& /*window*/, Rml::Element* /*zone*/) { m_docking.open("sampler"); }});
		struct SamplerZoom
		{
			const char* id;
			const char* action;
			const char* keys;
			const char* description;
		};
		for (const SamplerZoom& zoom :
			{SamplerZoom{"samplerPanel.zoomIn", "in", "H", "Zooms the sampler panel's display in."},
				SamplerZoom{"samplerPanel.zoomOut", "out", "G", "Zooms the sampler panel's display out."},
				SamplerZoom{
					"samplerPanel.zoomInVertically", "inVertically", "Shift+H", "Raises the sampler panel's waveform."},
				SamplerZoom{"samplerPanel.zoomOutVertically", "outVertically", "Shift+G",
					"Lowers the sampler panel's waveform."},
				SamplerZoom{
					"samplerPanel.zoomFull", "full", "Shift+F", "Shows the whole sample in the sampler panel."}})
		{
			m_keys.add({zoom.id, zoom.description,
				[this, action = std::string(zoom.action)](ui::Window& /*window*/, Rml::Element* /*zone*/)
				{
					if (const std::shared_ptr<ui::SamplerPanel> panel = m_sampler.lock())
						panel->zoomBy(action);
				}});
			m_keys.enableWhen(zoom.id,
				[this](ui::Window& /*window*/, Rml::Element* /*zone*/)
				{
					const std::shared_ptr<ui::SamplerPanel> panel = m_sampler.lock();
					return panel && panel->canZoom();
				});
			m_keys.bind({zoom.keys, zoom.id, engine::Json::object(), "sampler"});
		}
	}

	bool AppUi::poolAudioTarget(ui::Window& window, Rml::Element* zone)
	{
		if (const ui::Window* pool = m_docking.windowOf("pool"))
			return pool->id() == window.id();
		const auto name = zone != nullptr ? zone->GetAttribute<Rml::String>("focuszone", "") : Rml::String();
		return window.id() == m_main.id() && (name == "pool" || name == "lower") && m_docking.showing("pool");
	}

	bool AppUi::dragsToOtherWindow(const ui::Window& window)
	{
		const auto floatsIn = [this, &window](const char* panel)
		{
			const ui::Window* shown = m_docking.windowOf(panel);
			return shown != nullptr && shown->id() == window.id();
		};
		const std::shared_ptr<ui::MediaRack> media = m_mediaRack.lock();
		if (window.id() == m_main.id())
			return (m_arrangerLane && m_arrangerLane->draggingEvent() && m_shell.find(m_arrangerWindow) != nullptr) ||
				(m_eventDisplay && m_eventDisplay->draggingEvents() && m_docking.windowOf("sampler") != nullptr &&
					!floatsIn("sampler")) ||
				(media && !floatsIn("media") && media->dragging());
		if (window.id() == m_sampleEditor.window)
			return m_sampleEditor.editor && m_sampleEditor.editor->draggingRegion();
		const std::shared_ptr<ui::PoolPanel> pool = m_pool.lock();
		const std::shared_ptr<ui::SamplerPanel> sampler = m_sampler.lock();
		return (pool && floatsIn("pool") && pool->draggingClips()) ||
			(media && floatsIn("media") && media->dragging()) ||
			(sampler && floatsIn("sampler") && sampler->draggingPhrase());
	}

	void AppUi::dropAudioEventElsewhere(uint64_t event, float x, float y)
	{
		const std::shared_ptr<ui::SamplerPanel> panel = m_sampler.lock();
		if (!panel || !m_eventDisplay)
			return;
		const engine::Json& project = m_eventDisplay->project();
		if (!project.is_object())
			return;
		const engine::Json events = project.value("audioEvents", engine::Json::array());
		if (std::none_of(events.begin(), events.end(),
				[event](const engine::Json& each) { return each.value("id", uint64_t{0}) == event; }))
			return;
		const ui::Window* window = m_docking.windowOf("sampler");
		if (window == nullptr || window->id() == m_main.id())
			return;
		const std::optional<Rml::Vector2f> point = m_shell.windowPoint(m_main.id(), window->id(), x, y);
		if (!point)
			return;
		const ui::Size pixels = window->pixelSize();
		if (point->x < 0.0F || point->y < 0.0F || point->x >= static_cast<float>(pixels.width) ||
			point->y >= static_cast<float>(pixels.height))
			return;
		const Rml::Element* target = window->context().GetElementAtPoint(*point);
		if (target != nullptr)
			panel->dropEvent(event, *target);
	}

	void AppUi::dropSamplerPhrase(uint64_t track, float x, float y)
	{
		const ui::Window* window = m_docking.windowOf("sampler");
		if (window == nullptr || !m_eventDisplay)
			return;
		const std::optional<Rml::Vector2f> point = m_shell.windowPoint(window->id(), m_main.id(), x, y);
		if (!point)
			return;
		const ui::Size pixels = m_main.pixelSize();
		if (point->x < 0.0F || point->y < 0.0F || point->x >= static_cast<float>(pixels.width) ||
			point->y >= static_cast<float>(pixels.height))
			return;
		m_eventDisplay->dropPhrase(track, point->x, point->y);
	}

	void AppUi::dropPoolClips(const std::vector<uint64_t>& clips, float x, float y, bool shift)
	{
		if (!m_eventDisplay)
			return;
		const ui::Window* floating = m_docking.windowOf("pool");
		float targetX = x;
		float targetY = y;
		if (floating != nullptr)
		{
			const ui::Size pixels = floating->pixelSize();
			if (pixels.width <= 0 || pixels.height <= 0 ||
				(x >= 0.0F && y >= 0.0F && x < static_cast<float>(pixels.width) &&
					y < static_cast<float>(pixels.height)))
				return;
			const std::optional<Rml::Vector2f> point = m_shell.windowPoint(floating->id(), m_main.id(), x, y);
			if (!point)
				return;
			targetX = point->x;
			targetY = point->y;
		}
		const ui::Size pixels = m_main.pixelSize();
		if (targetX < 0.0F || targetY < 0.0F || targetX >= static_cast<float>(pixels.width) ||
			targetY >= static_cast<float>(pixels.height))
			return;
		m_eventDisplay->dropPoolClips(clips, targetX, targetY, shift);
	}

	void AppUi::dropSampleRegion(const engine::Json& region, float x, float y)
	{
		const ui::Window* source = m_shell.find(m_sampleEditor.window);
		if (source == nullptr || !m_eventDisplay)
			return;
		const ui::Size pixels = source->pixelSize();
		const double mouseX = x;
		const double mouseY = y;
		if (pixels.width <= 0 || pixels.height <= 0 ||
			(mouseX >= 0 && mouseY >= 0 && mouseX < pixels.width && mouseY < pixels.height))
			return;
		if (const std::optional<Rml::Vector2f> point = m_shell.windowPoint(source->id(), m_main.id(), x, y))
			m_eventDisplay->dropRegion(region, point->x, point->y);
	}

	bool AppUi::dropArrangerEvents(const std::string& events, float x, float y)
	{
		const ui::Window* editor = m_shell.find(m_arrangerWindow);
		if (editor == nullptr)
			return false;
		// Where the window system doesn't know window positions, x and y only say where the drag left the window, not
		// how far it went: the lane must not move the events by them, also when the drag is cancelled.
		const bool stay = !m_shell.windowSystem().windowPositionsKnown();
		const std::optional<Rml::Vector2f> point = m_shell.windowPoint(m_main.id(), editor->id(), x, y);
		if (!point)
			return stay;
		Rml::Element* target = editor->context().GetElementAtPoint(*point);
		const bool taken = target != nullptr &&
			!target->DispatchEvent(
				ui::g_arrangerDrop, {{"events", Rml::Variant(events)}, {"mouse_y", Rml::Variant(point->y)}});
		return taken || stay;
	}

	void AppUi::openAudioFunction(const std::string& file, bool sampleEditor, const std::string& clips)
	{
		AudioFunctionWindow& shown = m_audioFunctions[file];
		if (shown.document && shown.document->GetParentNode() != nullptr && m_shell.find(shown.window) != nullptr)
		{
			m_shell.raise(shown.window);
			return;
		}
		std::string events;
		std::pair<int64_t, int64_t> range{};
		if (sampleEditor && m_sampleEditor.editor)
		{
			if (m_sampleEditor.editor->event() != 0)
				events = std::to_string(m_sampleEditor.editor->event());
			range = m_sampleEditor.editor->analysisRange();
		}
		else if (clips.empty() && m_eventDisplay)
		{
			const auto& selection = m_eventDisplay->selection();
			for (const engine::Json& event : m_eventDisplay->project().at("audioEvents"))
				if (std::find(selection.begin(), selection.end(), event.at("id").get<uint64_t>()) != selection.end())
					events += event.at("id").dump() + " ";
		}
		if (events.empty() && clips.empty())
			return;
		ui::WindowSpec spec;
		spec.title = m_strings.text("statistics.title");
		if (file == "detect-silence.rml")
			spec.title = m_strings.text("detectSilence.title");
		else if (file == "spectrum-analyzer.rml")
			spec.title = m_strings.text("spectrum.title");
		spec.size = {760, 720};
		spec.hidden = m_hidden;
		const ui::Window& window = m_shell.open(spec);
		shown.window = window.id();
		auto* document = window.context().LoadDocument((m_resources / "ui" / file).generic_u8string());
		if (document == nullptr)
		{
			m_shell.close(shown.window);
			return;
		}
		document->SetAttribute("events", events);
		document->SetAttribute("clips", clips);
		if (sampleEditor && range.second > range.first)
		{
			document->SetAttribute("start", std::to_string(range.first));
			document->SetAttribute("end", std::to_string(range.second));
		}
		shown.document = document->GetObserverPtr();
		m_projectDialogs.erase(std::remove_if(m_projectDialogs.begin(), m_projectDialogs.end(),
								   [](const Rml::ObserverPtr<Rml::Element>& open) { return !open; }),
			m_projectDialogs.end());
		m_projectDialogs.push_back(shown.document);
		document->Show();
	}

	void AppUi::quickExportEnded(const engine::Json& job)
	{
		if (job.at("state") == "running" || m_quickExports.erase(job.at("id").get<uint64_t>()) == 0)
			return;
		if (job.at("state") == "done")
			m_openExternally(
				std::filesystem::u8path(job.at("result").at("path").get<std::string>()).parent_path(), false);
	}
}
