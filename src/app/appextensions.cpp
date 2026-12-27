// SPDX-License-Identifier: GPL-3.0-or-later
// Audio > Extensions (#185, docs/features/extensions.md, reference manual pp. 703-709) on the selected audio events.
#include "app/appui.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::app
{
	using engine::Json;

	namespace
	{
		const char* const g_title = "menu.audio.extensions";

		bool extended(const Json& clip)
		{
			const Json& processes = clip.at("processes");
			return !processes.empty() && processes.back().at("type") == "extension";
		}
	}

	bool AppUi::anyExtension(ui::Window& window, Rml::Element* zone)
	{
		const std::vector<const Json*> clips = processClips(processTarget(window, zone));
		return std::any_of(clips.begin(), clips.end(), [](const Json* clip) { return extended(*clip); });
	}

	void AppUi::changeExtensions(const ui::Window& window, const ProcessTarget& target, const std::string& plugin)
	{
		if (m_extensionRun.job != 0 || !m_eventDisplay || !m_eventDisplay->project().is_object())
			return; // one after the other: a running job fails when the project changes
		const Json& project = m_eventDisplay->project();
		std::map<uint64_t, int> users;
		for (const Json& event : project.at("audioEvents"))
			++users[event.at("clip").get<uint64_t>()];
		const std::vector<const Json*> clips = processClips(target);
		m_extensionRun = {window.id(), {}, 0, 0, 0, !plugin.empty()};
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
			Json parameters = {{"event", id}};
			if (!plugin.empty())
				parameters["plugin"] = plugin;
			// Only the selected events change: one whose clip others play gets a new version of it.
			if (int& left = users[event.at("clip").get<uint64_t>()]; left > 1)
			{
				parameters["sharedCopies"] = "newVersion";
				--left;
			}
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
		if (run.next == run.steps.size())
		{
			run.job = 0;
			if (run.open && run.clip != 0)
				openExtension(run.window, 0, run.clip);
			return;
		}
		const Json& step = run.steps[run.next++];
		m_binding.send(step.contains("plugin") ? "extension.set" : "extension.remove", step,
			[this](const engine::Result& result)
			{
				if (!result.ok())
				{
					m_extensionRun.job = 0;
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
		if (m_extensionRun.job == 0 || job.at("id") != m_extensionRun.job)
			return;
		m_extensionRun.job = 0;
		if (state != "done")
		{
			if (state == "failed")
				m_files.showNotice(m_extensionRun.window, g_title, job.at("error").get<std::string>());
			return;
		}
		if (m_extensionRun.clip == 0)
			m_extensionRun.clip = job.at("result").at("clip").get<uint64_t>();
		nextExtensionStep();
	}

	void AppUi::openExtension(ui::WindowId window, uint64_t event, uint64_t clip)
	{
		m_binding.send("extension.openEditor", clip != 0 ? Json{{"clip", clip}} : Json{{"event", event}},
			[this, window](const engine::Result& result)
			{
				if (!result.ok())
					m_files.showNotice(window, g_title, result.error);
			});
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
						openExtension(window.id(), 0, clip->at("id").get<uint64_t>());
						return;
					}
			});
		add("audio.makeExtensionPermanent",
			"Makes the edits of the selected audio events' extensions, and the processes before them, permanent.",
			[this](ui::Window& window, const ProcessTarget& target)
			{
				Json commands = Json::array();
				for (const Json* clip : processClips(target))
					if (extended(*clip))
						commands.push_back(
							{{"command", "clip.makeProcessingPermanent"}, {"parameters", {{"clip", clip->at("id")}}}});
				m_binding.send("history.transaction",
					{{"description", "Make extension permanent"}, {"commands", std::move(commands)}},
					[this, id = window.id()](const engine::Result& result)
					{
						if (!result.ok())
							m_files.showNotice(id, g_title, result.error);
					});
			});
		add("audio.removeExtension", "Removes the extensions of the selected audio events, with their edits.",
			[this](ui::Window& window, const ProcessTarget& target) { changeExtensions(window, target, ""); });
		m_extensionSubscriptions.push_back(m_binding.on(
			"job.finished", [this](const engine::Event& event) { extensionJobEnded(event.data.at("job")); }));
	}
}
