// SPDX-License-Identifier: GPL-3.0-or-later
// The media rack in the app (#196, docs/features/media-rack.md, reference manual pp. 761-804): its panel, the commands
// that show it, and what its items do in the project window.
#include "app/appui.h"
#include "ui/mediarack.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::app
{
	using engine::Json;
	using Kind = ui::MediaItem::Kind;

	namespace
	{
		std::vector<std::filesystem::path> filesOf(const std::vector<ui::MediaItem>& items)
		{
			std::vector<std::filesystem::path> files;
			for (const ui::MediaItem& item : items)
				if (item.kind == Kind::File)
					files.push_back(std::filesystem::u8path(item.id));
			return files;
		}
	}

	void AppUi::addMediaRack()
	{
		m_docking.add({"media", "panel.media", "project", "right", [this](Rml::Element& element)
			{
				ui::MediaRack::Actions actions;
				actions.insert = [this](const std::vector<ui::MediaItem>& items) { insertMedia(items); };
				actions.drop = [this](const std::vector<ui::MediaItem>& items, float x, float y)
				{ dropMedia(items, x, y); };
				actions.chooseFolder = [this](std::function<void(const std::string&)> chosen)
				{
					const ui::Window* window = m_docking.windowOf("media");
					ui::FileDialog dialog;
					dialog.kind = ui::FileDialogKind::Folder;
					dialog.title = m_strings.text("mediaRack.addFavorite");
					dialog.parent = (window != nullptr ? *window : m_main).id();
					m_shell.showFileDialog(dialog,
						[chosen = std::move(chosen)](const ui::FileDialogResult& result)
						{
							if (!result.files.empty())
								chosen(result.files.front().u8string());
						});
				};
				actions.editAttributes = [this](const std::vector<ui::MediaItem>& items)
				{ editMediaAttributes(items); };
				actions.later = [this](std::function<void()> task) { m_shell.post(std::move(task)); };
				auto rack = std::make_shared<ui::MediaRack>(m_binding, m_strings, element, std::move(actions));
				m_mediaRack = rack;
				return rack;
			}});
		// Moving a panel destroys its old view, so after the key or menu event.
		for (const bool floating : {false, true})
			m_keys.add({floating ? "window.mediaBrowser" : "window.mediaRack",
				floating ? "Shows the media rack in a window of its own." : "Shows the media rack in the right zone.",
				[this, floating](ui::Window& /*window*/, Rml::Element* /*zone*/)
				{
					m_shell.post(
						[this, floating]
						{
							m_docking.setFloating("media", floating);
							m_docking.open("media");
						});
				}});
		m_keys.bind({"F5", "window.mediaBrowser"}); // as the reference's window (reference manual p. 772)
	}

	std::function<void(const engine::Result&)> AppUi::mediaDone()
	{
		return [this](const engine::Result& result)
		{
			if (!result.ok())
				m_files.showError(m_main.id(), result.error);
		};
	}

	void AppUi::addMediaPlugin(const ui::MediaItem& item)
	{
		if (item.kind == Kind::Instrument)
		{
			m_binding.send(
				"track.add", {{"type", "instrument"}, {"instrument", item.id}, {"name", item.name}}, mediaDone());
			return;
		}
		// An effect track with the effect as its first insert (p. 770): one undo step, though the insert needs the new
		// track's channel, so two transactions with a merge key.
		const std::string merge = "media rack effect track " + std::to_string(++m_mediaEffectTracks);
		const auto step = [this, merge](
							  const char* command, Json parameters, std::function<void(const engine::Result&)> done)
		{
			m_binding.send("history.transaction",
				{{"description", m_strings.text("undo.addEffectTrack")}, {"merge", merge},
					{"commands", Json::array({{{"command", command}, {"parameters", std::move(parameters)}}})}},
				std::move(done));
		};
		step("track.add", {{"type", "effect"}, {"name", item.name}},
			[this, step, plugin = item.id](const engine::Result& added)
			{
				if (!added.ok())
					m_files.showError(m_main.id(), added.error);
				else
					step("plugin.insert",
						{{"channel", added.value.at("results").at(0).at("track").at("channel")}, {"plugin", plugin}},
						mediaDone());
			});
	}

	void AppUi::insertMedia(const std::vector<ui::MediaItem>& items)
	{
		if (!m_eventDisplay)
			return;
		if (const std::vector<std::filesystem::path> files = filesOf(items); !files.empty())
		{
			std::vector<std::string> paths;
			paths.reserve(files.size());
			for (const std::filesystem::path& file : files)
				paths.push_back(file.u8string());
			m_eventDisplay->insertFiles(paths);
		}
		for (const ui::MediaItem& item : items)
		{
			if (item.kind == Kind::TrackPreset)
			{
				m_binding.send("track.addFromPreset", {{"name", item.id}}, mediaDone());
			}
			else if (item.kind == Kind::FxChainPreset)
			{
				// Load FX Chain Preset (reference manual p. 803) onto the selected track, if there is one.
				const std::vector<uint64_t> tracks = m_trackList ? m_trackList->selection() : std::vector<uint64_t>();
				uint64_t channel = 0;
				for (const Json& each : m_eventDisplay->project().value("tracks", Json::array()))
					if (!tracks.empty() && each.at("id") == tracks.front() && each.at("type") != "midi")
						channel = each.at("channel").get<uint64_t>();
				if (channel != 0)
					m_binding.send("channel.loadFxChainPreset", {{"channel", channel}, {"name", item.id}}, mediaDone());
				else
					m_files.showError(m_main.id(), m_strings.text("mediaRack.loadFxChainNeedsTrack"));
			}
			else if (item.kind == Kind::Instrument || item.kind == Kind::Effect)
			{
				addMediaPlugin(item);
			}
		}
	}

	void AppUi::dropMedia(const std::vector<ui::MediaItem>& items, float x, float y)
	{
		if (!m_eventDisplay)
			return;
		const ui::Window* rack = m_docking.windowOf("media");
		const std::optional<std::pair<ui::WindowId, ui::Point>> dropped =
			m_shell.dropTarget(rack != nullptr ? rack->id() : m_main.id(), x, y);
		if (!dropped)
			return;
		ui::Window* window = m_shell.find(dropped->first);
		if (window == nullptr)
			return;
		const Rml::Vector2f at{static_cast<float>(dropped->second.x), static_cast<float>(dropped->second.y)};
		const Rml::Element* target = window->context().GetElementAtPoint(at);
		if (target == nullptr)
			return;
		// Files go where the system's file manager would drop them: tracks, the sampler panel, drum pads and so on.
		if (const std::vector<std::filesystem::path> files = filesOf(items); !files.empty())
			ui::dropFiles(*window, dropped->second, files);

		// What the rest is dropped on: the inspector, a mixer strip, or the track list or event display.
		const Rml::Element* const inspectorRoot = target->Closest(".inspector");
		const Rml::Element* strip = inspectorRoot == nullptr ? target->Closest(".mixer-channel") : nullptr;
		const std::shared_ptr<ui::Inspector> inspector = inspectorRoot != nullptr ? m_inspector.lock() : nullptr;
		if (inspectorRoot != nullptr && !inspector)
			return;
		uint64_t targetChannel = 0;
		if (inspector != nullptr)
		{
			targetChannel = inspector->shownChannel();
		}
		else if (strip != nullptr)
		{
			const auto channelText = strip->GetAttribute<Rml::String>("channel", "");
			targetChannel = std::strtoull(channelText.c_str(), nullptr, 10);
		}
		if (inspector != nullptr || strip != nullptr)
		{
			const Rml::Element* section = target->Closest("[section]");
			const std::string sectionName =
				section != nullptr ? section->GetAttribute<Rml::String>("section", "") : std::string();
			const bool inserts = sectionName == "inserts";
			const bool sends = sectionName == "sends";
			const bool effectTarget = inserts || sends;
			const uint64_t track = inspector != nullptr ? inspector->shownTrack() : 0;
			for (const ui::MediaItem& item : items)
			{
				if (item.kind == Kind::Instrument && inspector != nullptr && targetChannel != 0 &&
					inspector->shownInstrumentTrack())
					m_binding.send("channel.set", {{"channel", targetChannel}, {"instrument", item.id}}, mediaDone());
				else if (item.kind == Kind::TrackPreset && inspector != nullptr && track != 0)
					m_binding.send(
						"track.loadPreset", {{"name", item.id}, {"tracks", Json::array({track})}}, mediaDone());
				else if (item.kind == Kind::Effect && targetChannel != 0 && effectTarget)
					m_binding.send("plugin.insert", {{"channel", targetChannel}, {"plugin", item.id}}, mediaDone());
				else if (item.kind == Kind::FxChainPreset && targetChannel != 0 && inserts)
					m_binding.send(
						"channel.loadFxChainPreset", {{"channel", targetChannel}, {"name", item.id}}, mediaDone());
			}
			return;
		}
		// The track list and the event display are in the project window.
		if (window->id() != m_main.id())
			return;
		bool list = false;
		bool display = false;
		uint64_t track = 0;
		for (const Rml::Element* on = target; on != nullptr; on = on->GetParentNode())
		{
			list = list || on->GetId() == "track-list";
			display = display || on->GetId() == "event-display";
			if (track == 0 && on->GetTagName() == "listitem" && on->HasAttribute("type"))
				track = static_cast<uint64_t>(on->GetAttribute<double>("value", 0.0));
		}
		if (!list && !display)
			return;
		if (display)
		{
			const auto over = m_eventDisplay->trackAt(at.x, at.y);
			track = over ? over->first : 0;
		}
		uint64_t channel = 0;
		for (const Json& each : m_eventDisplay->project().value("tracks", Json::array()))
			if (each.at("id") == track && each.at("type") != "midi")
				channel = each.at("channel").get<uint64_t>();
		for (const ui::MediaItem& item : items)
		{
			if (item.kind == Kind::TrackPreset && track != 0)
			{
				m_binding.send("track.loadPreset", {{"name", item.id}, {"tracks", Json::array({track})}}, mediaDone());
			}
			else if (item.kind == Kind::TrackPreset)
			{
				m_binding.send("track.addFromPreset", {{"name", item.id}}, mediaDone());
			}
			// An FX chain preset dropped on a track loads onto its inserts (p. 803).
			else if (item.kind == Kind::FxChainPreset && channel != 0)
			{
				m_binding.send("channel.loadFxChainPreset", {{"channel", channel}, {"name", item.id}}, mediaDone());
			}
			// On the track list an effect makes a track of its own (p. 770), on a track's lane it is an insert.
			else if (item.kind == Kind::Effect && display && channel != 0)
			{
				m_binding.send("plugin.insert", {{"channel", channel}, {"plugin", item.id}}, mediaDone());
			}
			else if (item.kind == Kind::Instrument || item.kind == Kind::Effect)
			{
				addMediaPlugin(item);
			}
		}
	}

	void AppUi::editMediaAttributes(const std::vector<ui::MediaItem>& items)
	{
		// The user's own attributes are the dialog's too, so the library names them with their types (reference
		// manual p. 800).
		m_binding.send("mediaLibrary.get", Json::object(),
			[this, items](const engine::Result& result)
			{
				std::string users;
				if (result.ok())
					for (const Json& attribute : result.value.value("attributes", Json::array()))
						if (attribute.value("group", std::string()) == "user")
							users += (users.empty() ? "" : ";") + attribute.at("name").get<std::string>() + ":" +
								attribute.at("type").get<std::string>();
				showMediaAttributes(items, users);
			});
	}

	void AppUi::showMediaAttributes(const std::vector<ui::MediaItem>& items, const std::string& users)
	{
		std::string files;
		std::set<std::string> names;
		for (const ui::MediaItem& item : items)
		{
			files += (files.empty() ? "" : "\n") + item.id;
			for (const auto& attribute : item.attributes.items())
				names.insert(attribute.key());
		}
		// The values that all the files share, and the names of those that differ. The prefix keeps them apart from the
		// dialog's own attributes: a style would change how it looks.
		const auto text = [](const Json& value) -> std::string
		{
			if (value.is_string())
				return value.get<std::string>();
			if (value.is_boolean())
				return value.get<bool>() ? "yes" : "no";
			return ui::widgets::format(value.get<float>());
		};
		std::vector<std::pair<std::string, std::string>> attributes{{"files", files}, {"user-attributes", users}};
		std::string different;
		for (const std::string& name : names)
		{
			const Json first = items.front().attributes.value(name, Json());
			if (std::any_of(items.begin(), items.end(),
					[&](const ui::MediaItem& item) { return item.attributes.value(name, Json()) != first; }))
				different += (different.empty() ? "" : ",") + name;
			else
				attributes.emplace_back("value-" + name, text(first));
		}
		attributes.emplace_back("different", different);
		if (auto* open = dynamic_cast<Rml::ElementDocument*>(m_mediaAttributes.get());
			open != nullptr && open->GetParentNode() != nullptr)
			open->Close(); // it is about other files
		ui::Window* window = m_docking.windowOf("media");
		openOnce(window != nullptr ? *window : m_main, "media-attributes.rml", m_mediaAttributes, attributes);
	}
}
