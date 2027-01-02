// SPDX-License-Identifier: GPL-3.0-or-later
// Audio > Extensions (#185, docs/features/extensions.md, reference manual pp. 703-709) on the selected audio events.
#include "app/appui.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::app
{
	using engine::Json;

	namespace
	{
		const char* const g_title = "menu.audio.extensions";
		constexpr const char* g_panel = "extension";

		bool extended(const Json& clip)
		{
			const Json& processes = clip.at("processes");
			return !processes.empty() && processes.back().at("type") == "extension";
		}

		const Json* find(const Json& project, const char* kind, const Json& id)
		{
			for (const Json& each : project.at(kind))
				if (each.at("id") == id)
					return &each;
			return nullptr;
		}

		// Whether the clip's extension is that of a track that plays it, also in an inactive version: it changes for
		// the whole track, or for an event elsewhere in a new version of the clip.
		bool ofTrack(const Json& project, const Json& clip)
		{
			const Json& plugin = clip.at("processes").back().at("settings").at("plugin");
			const auto plays = [&](const Json& events)
			{
				return std::any_of(events.begin(), events.end(),
					[&](const Json& event)
					{
						if (event.at("clip") != clip.at("id") || event.value("part", uint64_t{0}) != 0)
							return false;
						const Json* track = find(project, "tracks", event.at("track"));
						return track != nullptr && !track->at("extension").is_null() &&
							track->at("extension").at("plugin") == plugin;
					});
			};
			const Json& versions = project.at("versionContents");
			return plays(project.at("audioEvents")) ||
				std::any_of(versions.begin(), versions.end(),
					[&](const Json& version) { return plays(version.at("audioEvents")); });
		}
	}

	bool AppUi::anyExtension(ui::Window& window, Rml::Element* zone)
	{
		const std::vector<const Json*> clips = processClips(processTarget(window, zone));
		return std::any_of(clips.begin(), clips.end(), [](const Json* clip) { return extended(*clip); });
	}

	void AppUi::changeExtensions(const ui::Window& window, const ProcessTarget& target, const std::string& plugin)
	{
		if (m_extensionRun.running || !m_eventDisplay || !m_eventDisplay->project().is_object())
			return; // one after the other: a running job fails when the project changes
		const Json& project = m_eventDisplay->project();
		const std::vector<const Json*> clips = processClips(target);
		m_extensionRun = {
			window.id(), {}, 0, 0, 0, target.events.empty() ? 0 : target.events.front(), !plugin.empty(), false};
		for (const Json& event : project.at("audioEvents"))
		{
			const auto id = event.at("id").get<uint64_t>();
			if (std::find(target.events.begin(), target.events.end(), id) == target.events.end())
				continue;
			const auto clip = std::find_if(
				clips.begin(), clips.end(), [&event](const Json* each) { return each->at("id") == event.at("clip"); });
			if (clip == clips.end())
				continue;
			const bool has = extended(**clip);
			if (plugin.empty() ? !has : has && (*clip)->at("processes").back().at("settings").at("plugin") == plugin)
				continue;
			// Only the event changes: one whose clip others play too gets a new version of it.
			Json parameters = {{"event", id}, {"sharedCopies", "newVersion"}};
			if (!plugin.empty())
				parameters["plugin"] = plugin;
			m_extensionRun.steps.push_back(std::move(parameters));
		}
		if (m_extensionRun.steps.empty() && !plugin.empty() && !target.events.empty())
			openExtension(window.id(), target.events.front()); // it has the extension
		else
			nextExtensionStep();
	}

	void AppUi::nextExtensionStep()
	{
		ExtensionRun& run = m_extensionRun;
		run.running = run.next != run.steps.size();
		if (!run.running)
		{
			run.job = 0;
			if (run.open && run.clip != 0)
				openExtension(run.window, run.event, run.clip);
			return;
		}
		const Json& step = run.steps[run.next++];
		m_binding.send(step.contains("plugin") ? "extension.set" : "extension.remove", step,
			[this](const engine::Result& result)
			{
				if (!result.ok())
				{
					m_extensionRun.job = 0;
					m_extensionRun.running = false;
					m_files.showNotice(m_extensionRun.window, g_title, result.error);
					return;
				}
				m_extensionRun.job = result.value.at("job").at("id").get<uint64_t>();
				// The job may have ended before its command's result came: job.get tells.
				m_binding.send("job.get", {{"job", m_extensionRun.job}},
					[this](const engine::Result& state)
					{
						if (state.ok())
							extensionJobEnded(state.value.at("job"));
					});
			});
	}

	void AppUi::extensionJobEnded(const Json& job)
	{
		const std::string state = job.at("state").get<std::string>();
		if (state == "running")
			return;
		// An edit in an extension's editor, or the editor itself, failed: the user sees why, whoever started it.
		const std::string kind = job.at("kind").get<std::string>();
		if (state == "failed" && (kind == "extension.edit" || kind == "extension.openEditor"))
			m_files.showNotice(m_main.id(), g_title, job.at("error").get<std::string>());
		if (m_trackExtensionJob != 0 && job.at("id") == m_trackExtensionJob)
		{
			m_trackExtensionJob = 0;
			if (state == "failed")
				m_files.showNotice(m_main.id(), g_title, job.at("error").get<std::string>());
			else if (state == "done" && !job.at("result").at("track").at("extension").is_null())
				showExtensionPanel();
		}
		if (m_extensionRun.job == 0 || job.at("id") != m_extensionRun.job)
			return;
		m_extensionRun.job = 0;
		if (state != "done")
		{
			m_extensionRun.running = false;
			if (state == "failed")
				m_files.showNotice(m_extensionRun.window, g_title, job.at("error").get<std::string>());
			return;
		}
		if (m_extensionRun.clip == 0)
			m_extensionRun.clip = job.at("result").at("clip").get<uint64_t>();
		nextExtensionStep();
	}

	void AppUi::openExtension(ui::WindowId /*window*/, uint64_t event, uint64_t clip)
	{
		if (clip == 0 && m_eventDisplay && m_eventDisplay->project().is_object())
			if (const Json* audio = find(m_eventDisplay->project(), "audioEvents", event))
				clip = audio->at("clip").get<uint64_t>();
		m_wantedExtension = clip;
		m_wantedExtensionEvent = event;
		if (m_extensionPanel.expired())
		{
			if (m_eventDisplay)
				m_extensionEvents = m_eventDisplay->selection();
			m_extensionTracks = m_trackList ? m_trackList->selection() : std::vector<uint64_t>();
		}
		m_extensionAnswers = 0; // the next step looks for it
		showExtensionPanel();
	}

	void AppUi::showExtensionPanel()
	{
		m_docking.open(g_panel);
		if (const std::shared_ptr<ui::ExtensionPanel> panel = m_extensionPanel.lock())
			panel->show();
	}

	void AppUi::makeExtensionsPermanent(ui::WindowId window, const ProcessTarget& target)
	{
		if (!m_eventDisplay || !m_eventDisplay->project().is_object())
			return;
		const Json& project = m_eventDisplay->project();
		std::set<uint64_t> clips = {target.clips.begin(), target.clips.end()};
		Json commands = Json::array();
		const auto add = [&commands](Json parameters)
		{ commands.push_back({{"command", "clip.makeProcessingPermanent"}, {"parameters", std::move(parameters)}}); };
		for (const uint64_t id : target.events)
		{
			const Json* event = find(project, "audioEvents", id);
			const Json* clip = event != nullptr ? find(project, "clips", event->at("clip")) : nullptr;
			if (clip == nullptr || !extended(*clip))
				continue;
			if (ofTrack(project, *clip))
				add({{"event", id}, {"sharedCopies", "newVersion"}});
			else
				clips.insert(clip->at("id").get<uint64_t>());
		}
		// The other events that play a clip play its edits too (reference manual p. 705).
		for (const uint64_t clip : clips)
			if (const Json* found = find(project, "clips", clip); found != nullptr && extended(*found))
				add({{"clip", clip}});
		m_binding.send("history.transaction",
			{{"description", m_strings.text("undo.makeExtensionPermanent")}, {"commands", std::move(commands)}},
			[this, window](const engine::Result& result)
			{
				if (!result.ok())
					m_files.showNotice(window, g_title, result.error);
			});
	}

	void AppUi::chooseEventExtension(const std::string& choice)
	{
		const ProcessTarget target = processTarget(m_main, nullptr);
		if (choice == ui::g_permanentExtension)
			makeExtensionsPermanent(m_main.id(), target);
		else
			changeExtensions(m_main, target, choice);
	}

	void AppUi::chooseTrackExtension(uint64_t track, const std::string& choice)
	{
		const bool permanent = choice == ui::g_permanentExtension;
		Json parameters = {{"track", track}};
		if (!permanent && !choice.empty())
			parameters["plugin"] = choice;
		m_binding.send(permanent ? "extension.makeTrackPermanent" : "extension.setTrack", std::move(parameters),
			[this, permanent](const engine::Result& result)
			{
				if (!result.ok())
				{
					m_files.showNotice(m_main.id(), g_title, result.error);
					return;
				}
				if (permanent)
					return;
				m_trackExtensionJob = result.value.at("job").at("id").get<uint64_t>();
				// The job may have ended before its command's result came: job.get tells.
				m_binding.send("job.get", {{"job", m_trackExtensionJob}},
					[this](const engine::Result& state)
					{
						if (state.ok())
							extensionJobEnded(state.value.at("job"));
					});
			});
	}

	std::shared_ptr<void> AppUi::createExtensionPanel(Rml::Element& element)
	{
		auto panel = std::make_shared<ui::ExtensionPanel>(
			m_binding, m_strings, element, [this](Rml::Element& area) { return desktopArea(area); });
		m_extensionPanel = panel;
		return panel;
	}

	std::optional<ui::EditorPlace> AppUi::desktopArea(Rml::Element& element)
	{
		if (!m_docking.showing(g_panel))
			return std::nullopt;
		const ui::Window* own = m_docking.windowOf(g_panel);
		const ui::Window& window = own != nullptr ? *own : m_main;
		const Rml::Vector2f at = element.GetAbsoluteOffset(Rml::BoxArea::Padding);
		const Rml::Vector2f size = element.GetBox().GetSize(Rml::BoxArea::Padding);
		const ui::Size pixels = window.pixelSize();
		if (size.x < 1.0F || size.y < 1.0F || pixels.width <= 0 || pixels.height <= 0)
			return std::nullopt;
		// An editor covers everything GNUbase shows there: a menu or a dialog in front of the area sends it away.
		// ponytail: asks at a grid of points, so something smaller than a sixth of the area can hide behind it.
		constexpr int grid = 6;
		for (int row = 0; row <= grid; ++row)
			for (int column = 0; column <= grid; ++column)
			{
				const Rml::Vector2f point(at.x + 0.5F + ((size.x - 1.0F) * static_cast<float>(column) / grid),
					at.y + 0.5F + ((size.y - 1.0F) * static_cast<float>(row) / grid));
				const Rml::Element* front = window.context().GetElementAtPoint(point);
				while (front != nullptr && front != &element)
					front = front->GetParentNode();
				if (front == nullptr)
					return std::nullopt;
			}
		if (!m_shell.fileDialogs().empty())
			return std::nullopt; // the OS shows it in front of the window
		// From the window's pixels to the desktop's, which some systems count apart.
		const ui::Rect bounds = m_shell.bounds(window.id());
		const float x = static_cast<float>(bounds.width) / static_cast<float>(pixels.width);
		const float y = static_cast<float>(bounds.height) / static_cast<float>(pixels.height);
		const auto whole = [](float value) { return static_cast<int>(std::lround(value)); };
		const ui::Rect area{bounds.x + whole(at.x * x), bounds.y + whole(at.y * y), std::max(whole(size.x * x), 1),
			std::max(whole(size.y * y), 1)};
		if (m_shell.covered(window.id(), area))
			return std::nullopt;
		return ui::EditorPlace{area, m_shell.x11Window(window.id())};
	}

	// A click into the editor docked in the panel, which looks like a part of GNUbase's window, while another
	// application is the active one: macOS activates neither the host process, which has the editor, nor GNUbase, and
	// only GNUbase can activate itself. The host process gives the editor the keys back.
	void AppUi::raiseExtension()
	{
		const std::shared_ptr<ui::ExtensionPanel> panel = m_extensionPanel.lock();
		if (!panel || !panel->docked() || ui::SdlWindowSystem::activeWithDockedEditor())
			return;
		const ui::Window* own = m_docking.windowOf(g_panel);
		m_shell.raise(own != nullptr ? own->id() : m_main.id());
	}

	ui::SelectedExtension AppUi::selectedExtension(const std::vector<uint64_t>& events) const
	{
		const Json& project = m_eventDisplay->project();
		const auto of = [&project](const Json& id)
		{
			ui::SelectedExtension selected;
			const Json* clip = find(project, "clips", id);
			if (clip == nullptr || !extended(*clip))
				return selected;
			const Json& settings = clip->at("processes").back().at("settings");
			selected.clip = id.get<uint64_t>();
			selected.plugin = settings.at("plugin").get<std::string>();
			selected.name = settings.at("name").get<std::string>();
			selected.clips = {selected.clip};
			return selected;
		};
		// The plug-in edits the clips of the other events with the same extension along, in one editor.
		const auto add = [&](ui::SelectedExtension& selected, const Json& event)
		{
			constexpr size_t most = 1024; // that extension.openEditor takes
			const auto clip = event.at("clip").get<uint64_t>();
			if (selected.clip == 0 || selected.clips.size() == most || of(clip).plugin != selected.plugin ||
				std::find(selected.clips.begin(), selected.clips.end(), clip) != selected.clips.end())
				return;
			selected.clips.push_back(clip);
			selected.events.push_back(event.at("id").get<uint64_t>());
		};
		const auto isSelected = [&events](const Json& event)
		{ return std::binary_search(events.begin(), events.end(), event.at("id").get<uint64_t>()); };
		if (m_wantedExtension != 0)
			if (ui::SelectedExtension wanted = of(m_wantedExtension); wanted.clip != 0)
			{
				wanted.event = m_wantedExtensionEvent;
				if (wanted.event != 0)
				{
					const Json* event = find(project, "audioEvents", wanted.event);
					if (event == nullptr || event->at("clip") != wanted.clip)
						wanted.event = 0;
				}
				if (wanted.event == 0)
					for (const Json& event : project.at("audioEvents"))
						if (event.at("clip") == wanted.clip && isSelected(event))
						{
							wanted.event = event.at("id").get<uint64_t>();
							break;
						}
				if (std::binary_search(events.begin(), events.end(), wanted.event))
					for (const Json& event : project.at("audioEvents"))
						if (isSelected(event))
							add(wanted, event);
				return wanted;
			}
		if (!events.empty())
		{
			ui::SelectedExtension found;
			for (const Json& event : project.at("audioEvents"))
			{
				if (!isSelected(event))
					continue;
				if (found.clip != 0)
				{
					add(found, event);
					continue;
				}
				found = of(event.at("clip"));
				if (found.clip != 0)
					found.event = event.at("id").get<uint64_t>();
			}
			return found;
		}
		for (const uint64_t id : m_extensionTracks)
		{
			const Json* track = find(project, "tracks", id);
			if (track == nullptr || track->at("extension").is_null())
				continue;
			std::vector<const Json*> all;
			for (const Json& event : project.at("audioEvents"))
				if (event.at("track") == id && event.value("part", uint64_t{0}) == 0)
					all.push_back(&event);
			std::stable_sort(all.begin(), all.end(),
				[](const Json* a, const Json* b) { return a->at("position") < b->at("position"); });
			if (!all.empty())
			{
				ui::SelectedExtension found = of(all.front()->at("clip"));
				found.event = all.front()->at("id").get<uint64_t>();
				for (const Json* event : all)
					add(found, *event);
				return found;
			}
		}
		return {};
	}

	void AppUi::leftExtension(std::vector<uint64_t> events)
	{
		m_binding.send("project.get", Json::object(),
			[this, events = std::move(events)](const engine::Result& result)
			{
				if (!result.ok())
					return;
				m_leftExtension.clear();
				for (const uint64_t id : events)
				{
					const Json* event = find(result.value, "audioEvents", id);
					if (event == nullptr || event->value("part", uint64_t{0}) != 0)
						continue;
					const Json* clip = find(result.value, "clips", event->at("clip"));
					const Json* track = find(result.value, "tracks", event->at("track"));
					if (clip != nullptr && extended(*clip) && track != nullptr && track->at("extension").is_null())
						m_leftExtension.push_back(id);
				}
			});
	}

	bool AppUi::followExtensions()
	{
		if (!m_eventDisplay || !m_eventDisplay->project().is_object())
			return false;
		const Json& project = m_eventDisplay->project();
		if (!m_leftExtension.empty() &&
			std::all_of(m_leftExtension.begin(), m_leftExtension.end(),
				[&project](uint64_t id)
				{
					// As soon as the display's project has the events where the drag put them.
					const Json* event = find(project, "audioEvents", id);
					const Json* track = event != nullptr ? find(project, "tracks", event->at("track")) : nullptr;
					return track != nullptr && track->at("extension").is_null();
				}))
			askExtensionBounce();
		const std::shared_ptr<ui::ExtensionPanel> panel = m_extensionPanel.lock();
		if (!panel)
			return false;
		std::vector<uint64_t> tracks = m_trackList ? m_trackList->selection() : std::vector<uint64_t>();
		const std::vector<uint64_t>& events = m_eventDisplay->selection();
		const bool selected = events != m_extensionEvents;
		// Add Event and Remove Event (reference manual pp. 704-705) act while the panel shows, and wait for the last
		// change to be done.
		const bool showing = m_docking.showing(g_panel);
		const ui::ExtensionPanel::Mode mode = showing ? panel->mode() : ui::ExtensionPanel::Mode::None;
		if (selected && mode != ui::ExtensionPanel::Mode::None && m_extensionRun.running)
			return showing && panel->docked();
		if (selected || tracks != m_extensionTracks || m_eventDisplay->answers() != m_extensionAnswers)
		{
			if (selected || tracks != m_extensionTracks)
			{
				m_wantedExtension = 0;
				m_wantedExtensionEvent = 0;
			}
			m_extensionEvents = events;
			m_extensionTracks = std::move(tracks);
			m_extensionAnswers = m_eventDisplay->answers();
			m_selectedExtension = selectedExtension(events);
		}
		if (selected && !events.empty() && mode != ui::ExtensionPanel::Mode::None)
		{
			const ProcessTarget target = processTarget(m_main, nullptr);
			const bool add = mode == ui::ExtensionPanel::Mode::Add;
			if (!target.events.empty() && (!add || !panel->plugin().empty()))
				changeExtensions(m_main, target, add ? panel->plugin() : std::string());
		}
		// An extension that is being removed doesn't open its editor; the project read after that says what is
		// selected.
		if (m_extensionRun.running && !m_extensionRun.open)
			m_selectedExtension = {};
		// Nor does the panel open another one while events get extensions one after the other: the plug-in may edit its
		// clip as its editor opens, and the next event's job fails when the project changes meanwhile.
		panel->update(m_extensionRun.running ? ui::SelectedExtension{} : m_selectedExtension);
		return showing && panel->docked();
	}

	void AppUi::addExtensions()
	{
		const auto add = [this](const char* id, const char* description, auto action)
		{
			m_keys.add({id, description, [this, action](ui::Window& window, Rml::Element* zone)
				{
					if (anyExtension(window, zone))
						action(window, processTarget(window, zone));
				}});
			m_keys.enableWhen(
				id, [this](ui::Window& window, Rml::Element* zone) { return anyExtension(window, zone); });
		};
		add("audio.openExtension", "Opens the editor of the selected audio event's extension.",
			[this](ui::Window& window, const ProcessTarget& target)
			{
				for (const Json* clip : processClips(target))
					if (extended(*clip))
					{
						uint64_t event = 0;
						if (m_eventDisplay && m_eventDisplay->project().is_object())
							for (const Json& each : m_eventDisplay->project().at("audioEvents"))
								if (each.at("clip") == clip->at("id") &&
									std::find(target.events.begin(), target.events.end(),
										each.at("id").get<uint64_t>()) != target.events.end())
								{
									event = each.at("id").get<uint64_t>();
									break;
								}
						openExtension(window.id(), event, clip->at("id").get<uint64_t>());
						return;
					}
			});
		add("audio.makeExtensionPermanent",
			"Makes the edits of the selected audio events' extensions, and the processes before them, permanent.",
			[this](ui::Window& window, const ProcessTarget& target) { makeExtensionsPermanent(window.id(), target); });
		add("audio.removeExtension", "Removes the extensions of the selected audio events, with their edits.",
			[this](ui::Window& window, const ProcessTarget& target) { changeExtensions(window, target, ""); });
		m_extensionSubscriptions.push_back(m_binding.on(
			"job.finished", [this](const engine::Event& event) { extensionJobEnded(event.data.at("job")); }));
		m_extensionSubscriptions.push_back(m_binding.on("project.reset",
			[this](const engine::Event&)
			{
				// Ids of the project before, which the new one may use for other things.
				m_leftExtension.clear();
				m_wantedExtension = 0;
				m_wantedExtensionEvent = 0;
			}));
	}
}
