// SPDX-License-Identifier: GPL-3.0-or-later
// Audio > Processes, Remove Processing and Make Processing Permanent (#2867, docs/features/offline-processing.md,
// reference manual pp. 575-595) on the selected audio events, the pool's selected clips or the sample editor's range,
// and Audio > Generate Harmony Voices.
#include "app/appui.h"
#include "ui/audioparteditor.h"
#include "ui/poolpanel.h"
#include "ui/stringtable.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <iterator>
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

		constexpr std::array<AudioProcess, 11> g_audioProcesses{{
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
				"Shifts the pitch of the selected audio, keeping its length, by settings that a dialog asks for."},
			{"audio.processRemoveDcOffset", "dcOffset", "Removes the DC offset of the selected audio."},
			{"audio.processReverse", "reverse", "Reverses the selected audio."},
			{"audio.processSilence", "silence", "Replaces the selected audio with silence."},
			{"audio.processStereoFlip", "stereoFlip",
				"Swaps, copies or mixes the channels of the selected stereo audio, as a dialog asks."},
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

	void AppUi::addAudioProcesses()
	{
		for (const AudioProcess& each : g_audioProcesses)
		{
			m_keys.add({each.id, each.description,
				[this, process = std::string(each.process)](ui::Window& window, Rml::Element* zone)
				{
					const ProcessTarget target = processTarget(window, zone);
					if (!canProcess(process, target))
						return;
					// Its Lua asks for the settings, if the process has any, and processes one clip after the other.
					std::vector<std::pair<std::string, std::string>> attributes = {
						{"process", process}, {"events", listOf(target.events)}, {"clips", listOf(target.clips)}};
					if (target.range.second > target.range.first)
					{
						attributes.emplace_back("start", std::to_string(target.range.first));
						attributes.emplace_back("end", std::to_string(target.range.second));
					}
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
