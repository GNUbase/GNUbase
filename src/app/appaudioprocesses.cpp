// SPDX-License-Identifier: GPL-3.0-or-later
// Audio > Processes, Remove Processing, Make Processing Permanent (#2867) and the offline processing window (#141,
// docs/features/offline-processing.md, reference manual pp. 575-598) on the selected audio events, the pool's selected
// clips or the sample editor's range, and Audio > Generate Harmony Voices.
#include "app/appui.h"
#include "ui/audioparteditor.h"
#include "ui/poolpanel.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::app
{
	using engine::Json;

	namespace
	{
		struct AudioProcess
		{
			const char* id;
			const char* process; // clip.addProcess's type, or remove for clip.removeProcess
			const char* description;
		};

		constexpr std::array<AudioProcess, 13> g_audioProcesses{{
			{"audio.processFadeIn", "fadeIn",
				"Fades the selected audio in, with a curve shape that a dialog asks for."},
			{"audio.processFadeOut", "fadeOut",
				"Fades the selected audio out, with a curve shape that a dialog asks for."},
			{"audio.processGain", "gain", "Changes the level of the selected audio by a gain that a dialog asks for."},
			{"audio.processInvertPhase", "invertPhase",
				"Inverts the phase of the selected audio; for stereo audio a dialog asks for the channels."},
			{"audio.processNormalize", "normalize",
				"Normalizes the selected audio to a peak level or loudness that a dialog asks for."},
			{"audio.processPitchShift", "pitchShift",
				"Shifts the pitch of the selected audio, with or without its length, by settings that a dialog asks "
				"for."},
			{"audio.processRemoveDcOffset", "dcOffset", "Removes the DC offset of the selected audio."},
			{"audio.processResample", "resample",
				"Makes the selected audio longer and lower, or shorter and higher, by a sample rate that a dialog asks "
				"for."},
			{"audio.processReverse", "reverse", "Reverses the selected audio."},
			{"audio.processSilence", "silence", "Replaces the selected audio with silence."},
			{"audio.processStereoFlip", "stereoFlip",
				"Swaps, copies or mixes the channels of the selected stereo audio, as a dialog asks."},
			{"audio.processTimeStretch", "timeStretch",
				"Changes the length and tempo of the selected audio, keeping its pitch, by settings that a dialog asks "
				"for."},
			{"audio.removeProcessing", "remove",
				"Removes the offline processing of the selected audio events' clips, which then play their original "
				"audio."},
		}};

		std::string listOf(const std::vector<uint64_t>& ids)
		{
			std::string text;
			for (const uint64_t id : ids)
				text += std::to_string(id) + " ";
			return text;
		}

		bool processed(const Json& clip)
		{
			return !clip.at("processes").empty();
		}
	}

	AppUi::ProcessTarget AppUi::processTarget(ui::Window& window, Rml::Element* zone)
	{
		ProcessTarget target;
		if (window.id() == m_sampleEditor.window && m_sampleEditor.editor)
		{
			if (m_sampleEditor.editor->event() != 0)
				target.events = {m_sampleEditor.editor->event()};
			target.range = m_sampleEditor.editor->analysisRange();
		}
		else if (poolAudioTarget(window, zone))
		{
			if (const auto pool = m_pool.lock())
				target.clips = pool->selectedClips();
		}
		else if (const ui::AudioPartEditor* editor = audioPartEditorOf(zone))
		{
			target.events = editor->selection();
		}
		else if (m_eventDisplay)
		{
			// Not selected(), which walks every event: the main menu asks for each of its items in every frame.
			const auto& audio = m_eventDisplay->audioEventSpans();
			const std::vector<uint64_t>& selection = m_eventDisplay->selection();
			std::copy_if(selection.begin(), selection.end(), std::back_inserter(target.events),
				[&audio](uint64_t id) { return audio.count(id) != 0; });
		}
		return target;
	}

	std::vector<const Json*> AppUi::processClips(const ProcessTarget& target) const
	{
		std::vector<const Json*> clips;
		if (!m_eventDisplay || !m_eventDisplay->project().is_object())
			return clips;
		const Json& project = m_eventDisplay->project();
		std::vector<uint64_t> ids = target.clips;
		for (const Json& event : project.at("audioEvents"))
			if (std::find(target.events.begin(), target.events.end(), event.at("id").get<uint64_t>()) !=
				target.events.end())
				ids.push_back(event.at("clip").get<uint64_t>());
		for (const Json& clip : project.at("clips"))
			if (std::find(ids.begin(), ids.end(), clip.at("id").get<uint64_t>()) != ids.end())
				clips.push_back(&clip);
		return clips;
	}

	bool AppUi::canProcess(const std::string& process, const ProcessTarget& target) const
	{
		if ((target.events.empty() && target.clips.empty()) || !m_eventDisplay ||
			!m_eventDisplay->project().is_object())
			return false;
		const Json& project = m_eventDisplay->project();
		if (process == "remove")
		{
			// The events' clips only when the project has a processed clip at all.
			if (std::none_of(project.at("clips").begin(), project.at("clips").end(), processed))
				return false;
			const std::vector<const Json*> clips = processClips(target);
			return std::any_of(clips.begin(), clips.end(), [](const Json* clip) { return processed(*clip); });
		}
		if (process != "stereoFlip")
			return true;
		const std::vector<const Json*> clips = processClips(target);
		return !clips.empty() &&
			std::all_of(clips.begin(), clips.end(),
				[&project](const Json* clip)
				{
					return std::any_of(project.at("media").begin(), project.at("media").end(), [clip](const Json& media)
						{ return media.at("id") == clip->at("media") && media.at("channels") == 2; });
				});
	}

	std::vector<std::pair<std::string, std::string>> AppUi::processAttributes(const ProcessTarget& target)
	{
		std::vector<std::pair<std::string, std::string>> attributes = {
			{"events", listOf(target.events)}, {"clips", listOf(target.clips)}};
		if (target.range.second > target.range.first)
		{
			attributes.emplace_back("start", std::to_string(target.range.first));
			attributes.emplace_back("end", std::to_string(target.range.second));
		}
		return attributes;
	}

	std::map<ui::WindowId, AppUi::ProcessTarget> AppUi::selectedAudio()
	{
		std::map<ui::WindowId, ProcessTarget> selected;
		for (ui::Window* window : m_shell.windows())
		{
			if (window->id() == m_offlineWindow)
				continue;
			Rml::Element* zone = window->context().GetFocusElement();
			while (zone != nullptr && zone->GetAttribute<Rml::String>("focuszone", "").empty())
				zone = zone->GetParentNode();
			selected[window->id()] = processTarget(*window, zone);
		}
		return selected;
	}

	void AppUi::toggleOfflineProcessing(ui::Window& window, Rml::Element* zone)
	{
		if (m_shell.find(m_offlineWindow) != nullptr)
		{
			m_shell.close(m_offlineWindow);
			m_docking.saveWindows();
			return;
		}
		const ProcessTarget target = processTarget(window, zone);
		ui::WindowSpec spec;
		spec.title = m_strings.text("offlineProcessing.title");
		spec.size = {680, 420};
		spec.bounds = m_docking.bounds("offlineProcessing");
		spec.hidden = m_hidden;
		const ui::Window& opened = m_shell.open(spec);
		m_offlineWindow = opened.id();
		const std::filesystem::path file = m_resources / "ui" / "offline-processing.rml";
		Rml::ElementDocument* document = opened.context().LoadDocument(file.generic_u8string());
		if (document == nullptr)
		{
			m_shell.close(m_offlineWindow);
			throw std::runtime_error("cannot load the offline processing window from " + file.u8string());
		}
		m_offlineDocument = document->GetObserverPtr();
		m_selectedAudio = selectedAudio();
		showInOfflineWindow(target);
		document->Show();
		m_docking.saveWindows();
	}

	void AppUi::showInOfflineWindow(const ProcessTarget& target)
	{
		for (const char* name : {"events", "clips", "start", "end"})
			m_offlineDocument->RemoveAttribute(name);
		for (const auto& [name, value] : processAttributes(target))
			m_offlineDocument->SetAttribute(name, value);
		m_offlineDocument->DispatchEvent("offlinerefresh", Rml::Dictionary());
	}

	void AppUi::followSelectedAudio()
	{
		if (m_shell.find(m_offlineWindow) == nullptr || !m_offlineDocument)
			return;
		std::map<ui::WindowId, ProcessTarget> selected = selectedAudio();
		const ProcessTarget* changed = nullptr;
		for (const auto& [window, target] : selected)
			if (const auto before = m_selectedAudio.find(window);
				before == m_selectedAudio.end() || !(before->second == target))
				changed = &target;
		if (changed != nullptr)
			showInOfflineWindow(*changed);
		m_selectedAudio = std::move(selected);
	}

	void AppUi::addAudioProcesses()
	{
		m_keys.add({"window.offlineProcessing",
			"Opens or closes the offline processing window, which lists the processes of the selected audio.",
			[this](ui::Window& window, Rml::Element* zone)
			{
				m_shell.post(
					[this, id = window.id(), focused = zone != nullptr ? zone->GetObserverPtr() : nullptr]
					{
						ui::Window* from = m_shell.find(id);
						toggleOfflineProcessing(
							from != nullptr ? *from : m_main, from != nullptr ? focused.get() : nullptr);
					});
			}});
		m_keys.bind({"F7", "window.offlineProcessing"});
		m_shell.eachStep(
			[this]
			{
				followSelectedAudio();
				return false;
			});
		// The window's Lua rebuilds its list and settings after the event handler that asks for it.
		m_lua.addFunction("ui.refreshOfflineProcessing",
			[this](const engine::Json&)
			{
				m_shell.post(
					[open = m_offlineDocument]
					{
						if (open && open->GetParentNode() != nullptr)
							open->DispatchEvent("offlinerefresh", Rml::Dictionary());
					});
				return engine::Json::object();
			});
		for (const AudioProcess& each : g_audioProcesses)
		{
			m_keys.add({each.id, each.description,
				[this, process = std::string(each.process)](ui::Window& window, Rml::Element* zone)
				{
					const ProcessTarget target = processTarget(window, zone);
					if (!canProcess(process, target))
						return;
					// Its Lua asks for the settings, if the process has any, and processes one clip after the other.
					std::vector<std::pair<std::string, std::string>> attributes = processAttributes(target);
					attributes.emplace_back("process", process);
					openOnce(window, "audio-process.rml", m_audioProcess, attributes);
				}});
			m_keys.enableWhen(each.id,
				[this, process = std::string(each.process)](ui::Window& window, Rml::Element* zone)
				{ return canProcess(process, processTarget(window, zone)); });
		}
		m_keys.add({"audio.makeProcessingPermanent",
			"Makes the offline processing of the selected audio events' clips permanent, so that the sample editor can "
			"edit them again.",
			[this](ui::Window& window, Rml::Element* zone)
			{
				Json commands = Json::array();
				for (const Json* clip : processClips(processTarget(window, zone)))
					if (processed(*clip))
						commands.push_back(
							{{"command", "clip.makeProcessingPermanent"}, {"parameters", {{"clip", clip->at("id")}}}});
				if (!commands.empty())
					m_binding.send("history.transaction",
						{{"description", m_strings.text("undo.makeOfflineProcessingPermanent")},
							{"commands", std::move(commands)}},
						[this, id = window.id()](const engine::Result& result)
						{
							if (!result.ok())
								m_files.showNotice(id, "audioProcess.makePermanent", result.error);
						});
			}});
		m_keys.enableWhen("audio.makeProcessingPermanent", [this](ui::Window& window, Rml::Element* zone)
			{ return canProcess("remove", processTarget(window, zone)); });
	}

	void AppUi::addHarmonyVoices()
	{
		// One audio event at a time (p. 690).
		const auto eventOf = [this](ui::Window& window, Rml::Element* zone)
		{
			const ProcessTarget target = processTarget(window, zone);
			return target.events.size() == 1 && target.clips.empty() ? target.events.front() : uint64_t{0};
		};
		m_keys.add({"audio.generateHarmonyVoices",
			"Opens Generate Harmony Voices for the selected audio event: up to four copies of monophonic audio on new "
			"tracks, moved to the voices of the chord track's chords.",
			[this, eventOf](ui::Window& window, Rml::Element* zone)
			{
				if (const uint64_t event = eventOf(window, zone); event != 0)
					openOnce(window, "harmony-voices.rml", m_harmonyVoices, {{"events", std::to_string(event)}});
			}});
		m_keys.enableWhen("audio.generateHarmonyVoices",
			[eventOf](ui::Window& window, Rml::Element* zone) { return eventOf(window, zone) != 0; });
	}
}
