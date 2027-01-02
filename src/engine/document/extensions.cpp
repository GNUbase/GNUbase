// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/extensions.h"

#include "engine/document/editorsettings.h"
#include "engine/document/offlineprocessing.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/jobs/jobs.h"
#include "engine/media/backup.h"
#include "engine/midi/harmony.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginmanager.h"
#include "platform/log.h"
#include "plugin/extensions.h"

#include <algorithm>
#include <cmath>
#include <exception>
#include <filesystem>
#include <future>
#include <optional>
#include <set>
#include <stdexcept>
#include <utility>

namespace gnubase::engine
{
	namespace
	{
		constexpr uint32_t g_block = 1024;

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		Json objectSchema(Json properties, const std::vector<std::string>& required = {})
		{
			return {{"type", "object"}, {"properties", std::move(properties)}, {"required", required},
				{"additionalProperties", false}};
		}

		// A rendering plugin's host: nothing it asks for matters while its blocks are fetched.
		class SilentHost final : public plugin::Host
		{
		public:
			void requestRestart() override {}
			void requestProcess() override {}
			void requestCallback() override {}
			void* extension(std::string_view /*id*/) override { return nullptr; }
		};

		// For rendering outside a job.
		class NoJob final : public JobContext
		{
		public:
			bool cancelled() const override { return false; }
			void progress(double /*fraction*/, const std::string& /*detail*/) override {}
			Json command(std::string name, Json /*parameters*/) override
			{
				throw std::logic_error("no job to run " + name);
			}
			void missingFile(const std::string& /*path*/) override {}
		};

		plugins::PluginRef pluginOf(Engine& engine, const Json& settings)
		{
			const std::optional<plugins::PluginRef> ref =
				engine.pluginManager().ref(settings.at("plugin").get<std::string>());
			if (!ref)
				throw std::runtime_error(
					"the extension " + settings.at("name").get<std::string>() + " isn't installed");
			return *ref;
		}

		// [plugin job thread] Gives a new plugin its audio, which nobody edited yet.
		void openSource(plugin::Plugin& plugin, const MediaFile& input)
		{
			auto* access = plugin::extension<plugin::RandomAccess>(plugin);
			if (access == nullptr)
				throw std::runtime_error("the plugin can't be used as an extension");
			// Every clip's extension is a document of its own, so the id only has to stay the same.
			if (!access->openAudioSource({"audio", std::filesystem::u8path(input.path).stem().u8string(), input.path,
					input.sampleRate, static_cast<uint32_t>(input.channels), static_cast<uint64_t>(input.length)}))
				throw std::runtime_error("the extension can't open the audio");
		}

		// [plugin job thread] Gives a plugin with its audio the edits, if there are any.
		void loadEdits(plugin::Plugin& plugin, const std::vector<uint8_t>& edits)
		{
			if (edits.empty())
				return;
			// Without them it would play, and an editor save, the audio as if nobody had edited it.
			auto* state = plugin::extension<plugin::State>(plugin);
			if (state == nullptr || !state->loadState(edits.data(), edits.size(), plugin::StateContext::Project))
				throw std::runtime_error("the extension doesn't take its edits");
		}

		std::vector<uint8_t> editsOf(const Json& settings)
		{
			return fromBase64(settings.at("state").get<std::string>()).value_or(std::vector<uint8_t>());
		}

		// The area of the desktop that a command's parameters give.
		std::optional<plugin::EditorArea> areaOf(const Json& parameters)
		{
			if (!parameters.contains("area"))
				return std::nullopt;
			const Json& area = parameters.at("area");
			return plugin::EditorArea{area.at("x").get<int32_t>(), area.at("y").get<int32_t>(),
				area.at("width").get<uint32_t>(), area.at("height").get<uint32_t>()};
		}

		// The event that a command's sharedCopies wants a new version of the clip for, or 0.
		ObjectId newVersionEvent(const Json& parameters)
		{
			return parameters.value("sharedCopies", std::string()) == "newVersion"
				? parameters.value("event", ObjectId{0})
				: 0;
		}

		int circleOfFifths(int pitchClass)
		{
			const int pc = ((pitchClass % 12) + 12) % 12;
			const int index = (7 * pc) % 12;
			return index > 7 ? index - 12 : index;
		}
	}

	// The project time in seconds where the clip's first frame plays: the start of the event the editor is for, or
	// of the first event that plays the clip, less the event's offset into the clip. 0 without an event.
	double clipStartSeconds(const Project& project, ObjectId clip, ObjectId eventId)
	{
		const AudioEvent* chosen = nullptr;
		if (eventId != 0)
		{
			const auto found = project.audioEvents.find(eventId);
			if (found != project.audioEvents.end() && found->second.clip == clip)
				chosen = &found->second;
		}
		if (chosen == nullptr)
		{
			time::Samples earliest = 0;
			for (const auto& entry : project.audioEvents)
			{
				const AudioEvent& event = entry.second;
				if (event.clip != clip)
					continue;
				const time::Samples start = time::toSamples(event.position, project.tempo, project.sampleRate);
				if (chosen == nullptr || start < earliest)
				{
					chosen = &event;
					earliest = start;
				}
			}
		}
		if (chosen == nullptr)
			return 0.0;
		const double samples =
			static_cast<double>(time::toSamples(chosen->position, project.tempo, project.sampleRate)) +
			eventSamples(project, *chosen, -static_cast<double>(chosen->offset));
		return samples / project.sampleRate;
	}

	plugin::MusicalContent musicalContentOf(const Project& project, double startSeconds)
	{
		plugin::MusicalContent content;
		content.startSeconds = startSeconds;
		const std::vector<time::TempoPoint>& points = project.tempo.points();
		const auto addTempo = [&content, &project](double tick)
		{ content.tempo.push_back({project.tempo.toSecondsExact(tick), tick / time::g_ticksPerQuarter}); };
		for (size_t i = 0; i < points.size(); ++i)
		{
			const time::TempoPoint& point = points[i];
			if (i > 0 && point.ramp)
			{
				const time::TempoPoint& previous = points[i - 1];
				const auto start = static_cast<double>(previous.position);
				const auto end = static_cast<double>(point.position);
				const double beats = (end - start) / static_cast<double>(time::g_ticksPerQuarter);
				const int steps = std::clamp(static_cast<int>(std::ceil(std::abs(beats))), 1, 64);
				for (int k = 1; k <= steps; ++k)
					addTempo(start + ((end - start) * static_cast<double>(k) / static_cast<double>(steps)));
			}
			else
			{
				addTempo(static_cast<double>(point.position));
			}
		}
		// ARA takes the tempo after the last point from the last two entries: add one a quarter note after the last
		// point, at its tempo.
		const time::TempoPoint& last = points.back();
		const double nextTick = static_cast<double>(last.position) + static_cast<double>(time::g_ticksPerQuarter);
		content.tempo.push_back({project.tempo.toSecondsExact(nextTick), nextTick / time::g_ticksPerQuarter});
		for (const time::SignatureChange& change : project.signatures.changes())
		{
			const double quarters =
				static_cast<double>(project.signatures.barStart(change.bar)) / time::g_ticksPerQuarter;
			content.bars.push_back({change.signature.numerator, change.signature.denominator, quarters});
		}
		if (project.rootKey >= 0)
		{
			plugin::MusicalKeySignature key;
			key.root = circleOfFifths(project.rootKey);
			for (const int interval : {0, 2, 4, 5, 7, 9, 11})
				key.intervals[static_cast<size_t>(interval)] = 0xFF;
			key.quarters = 0.0;
			content.keys.push_back(key);
		}
		if (!project.chords.mute)
		{
			for (const ChordEvent& event : project.chords.events)
			{
				const time::Ticks shifted =
					time::toTicks(event.position, project.tempo, project.sampleRate) + project.chords.shiftChords;
				const time::Ticks ticks = std::max<time::Ticks>(0, shifted);
				plugin::MusicalChord chord;
				chord.name = event.text;
				chord.quarters = static_cast<double>(ticks) / time::g_ticksPerQuarter;
				if (const std::optional<midi::ChordSymbol> parsed = midi::parseChord(event.text);
					parsed && parsed->root >= 0)
				{
					chord.root = circleOfFifths(parsed->root);
					chord.bass = parsed->bass >= 0 ? circleOfFifths(parsed->bass) : chord.root;
					for (const int interval : midi::chordIntervals(*parsed))
						if (interval >= 0 && interval < 12)
							chord.intervals[static_cast<size_t>(interval)] = 0xFF;
				}
				// Several chords shifted before the project's start all start at 0; the last one counts.
				if (!content.chords.empty() && content.chords.back().quarters == chord.quarters)
					content.chords.back() = std::move(chord);
				else
					content.chords.push_back(std::move(chord));
			}
			// ARA lets the first chord apply before it too; before a first chord not at 0 there is an undefined one.
			if (!content.chords.empty() && content.chords.front().quarters > 0.0)
			{
				plugin::MusicalChord undefined;
				undefined.name = "X";
				content.chords.insert(content.chords.begin(), std::move(undefined));
			}
		}
		return content;
	}

	namespace
	{
		// The buffers of a plugin's audio ports, as blocks pass them.
		struct Ports
		{
			std::vector<std::vector<float>> samples;
			std::vector<std::vector<float*>> channels;
			std::vector<plugin::AudioBuffer> buffers;

			Ports(plugin::Plugin& plugin, bool input)
			{
				const auto* ports = plugin::extension<plugin::AudioPorts>(plugin);
				const uint32_t count = ports != nullptr ? ports->audioPortCount(input) : 0;
				for (uint32_t i = 0; i < count; ++i)
				{
					plugin::AudioPortInfo info;
					static_cast<void>(ports->audioPortInfo(input, i, info));
					samples.emplace_back(size_t{info.channelCount} * g_block);
					std::vector<float*>& pointers = channels.emplace_back();
					for (uint32_t c = 0; c < info.channelCount; ++c)
						pointers.push_back(samples.back().data() + (size_t{c} * g_block));
					// An input is silent: every channel is constant.
					const uint64_t silent =
						info.channelCount >= 64 ? ~uint64_t{0} : (uint64_t{1} << info.channelCount) - 1;
					buffers.push_back({pointers.data(), info.channelCount, input ? silent : 0});
				}
			}
		};
	}

	const OfflineProcess* extensionOf(const Clip& clip)
	{
		return !clip.processes.empty() && clip.processes.back().type == g_extensionProcess ? &clip.processes.back()
																						   : nullptr;
	}

	Json extensionPlugin(Engine& engine, const std::string& id)
	{
		Json plugin = engine.pluginManager().entry(id);
		require(!plugin.is_null(), "unknown plugin " + id);
		const Json& features = plugin.at("features");
		require(std::find(features.begin(), features.end(), plugin::g_randomAccessFeature) != features.end(),
			plugin.at("name").get<std::string>() + " is no extension: it doesn't support ARA");
		return plugin;
	}

	Json normalizedExtensionSettings(const Json& given)
	{
		require(given.is_object() && given.contains("plugin") && given.at("plugin").is_string() &&
				given.value("name", Json("")).is_string() && given.value("state", Json("")).is_string(),
			"an extension has a plugin, a name and a state");
		const std::string state = given.value("state", std::string());
		require(fromBase64(state).has_value(), "an extension's state must be base64");
		return {{"plugin", given.at("plugin")}, {"name", given.value("name", std::string())}, {"state", state}};
	}

	std::vector<uint8_t> playExtension(Engine& engine, const Json& settings, const MediaFile& input,
		const std::function<void(const float* frames, size_t count)>& write, const plugin::MusicalContent* musical)
	{
		plugins::HostManager& hosts = engine.pluginHosts();
		SilentHost host;
		// Destroyed on the plugin job thread, whatever happens.
		struct Instance
		{
			explicit Instance(plugins::HostManager& manager) : hosts(manager) {}
			~Instance()
			{
				if (!plugin)
					return; // it couldn't be made
				try
				{
					hosts
						.run(
							[this]
							{
								plugin->deactivate();
								plugin = nullptr;
							})
						.get();
				}
				catch (const std::exception& error)
				{
					logging::warning("Extension: ending its plugin failed: {}", error.what());
				}
			}
			Instance(const Instance&) = delete;
			Instance& operator=(const Instance&) = delete;
			Instance(Instance&&) = delete;
			Instance& operator=(Instance&&) = delete;

			plugins::HostManager& hosts;
			std::unique_ptr<plugin::remote::RemotePlugin> plugin;
		} instance(hosts);
		instance.plugin = hosts.load(pluginOf(engine, settings), &host).get();
		plugin::remote::RemotePlugin& plugin = *instance.plugin;

		std::vector<uint8_t> edits = editsOf(settings);
		uint32_t latency = 0;
		hosts
			.run(
				[&]
				{
					openSource(plugin, input);
					if (musical != nullptr)
						if (auto* access = plugin::extension<plugin::RandomAccess>(plugin); access != nullptr)
							static_cast<void>(access->setMusicalContent(*musical));
					loadEdits(plugin, edits);
					if (auto* state = plugin::extension<plugin::State>(plugin); edits.empty() && state != nullptr)
						static_cast<void>(state->saveState(edits, plugin::StateContext::Project));
					// A plugin that keeps its stereo ports plays mono audio on both sides.
					if (auto* ports = plugin::extension<plugin::ConfigurableAudioPorts>(plugin);
						ports != nullptr && input.channels == 1)
						static_cast<void>(ports->applyAudioPortRequests({{true, 0, 1, plugin::ChannelLayout::Mono, 0},
							{false, 0, 1, plugin::ChannelLayout::Mono, 0}}));
					if (!plugin.setProcessMode(plugin::ProcessMode::Offline) ||
						!plugin.activate(input.sampleRate, 1, g_block))
						throw std::runtime_error("the extension can't play the audio");
					latency = plugin.latency();
				})
			.get();

		Ports inputs(plugin, true);
		Ports outputs(plugin, false);
		const auto channels = static_cast<size_t>(input.channels);
		if (outputs.channels.empty() || outputs.channels.front().size() < channels)
			throw std::runtime_error("the extension doesn't play " + std::to_string(channels) + " channels");
		if (!plugin.startProcessing())
			throw std::runtime_error("the extension can't play the audio");
		const plugin::EventList none;
		plugin::EventList events(256);
		std::vector<float> frames(g_block * channels);
		time::Samples skip = latency;
		for (time::Samples at = 0, written = 0; written < input.length; at += g_block)
		{
			events.clear();
			plugin::TransportSegment segment;
			segment.transport.flags = plugin::Transport::Playing;
			segment.transport.position = at;
			const plugin::Process process{g_block, at, plugin::ProcessMode::Offline, inputs.buffers.data(),
				static_cast<uint32_t>(inputs.buffers.size()), outputs.buffers.data(),
				static_cast<uint32_t>(outputs.buffers.size()), none, events, &segment, 1};
			if (plugin.process(process) == plugin::ProcessStatus::Error)
				throw std::runtime_error("the extension failed while it played the audio");
			const time::Samples first = std::min<time::Samples>(skip, g_block);
			skip -= first;
			const auto count = static_cast<size_t>(std::min(g_block - first, input.length - written));
			for (size_t c = 0; c < channels; ++c)
				for (size_t i = 0; i < count; ++i)
					frames[(i * channels) + c] = outputs.channels.front()[c][static_cast<size_t>(first) + i];
			write(frames.data(), count);
			written += static_cast<time::Samples>(count);
		}
		plugin.stopProcessing();
		return edits;
	}

	// ---- Open editors ----

	// What the instances are made with, by the plugin id their slots have, for the plugin job thread.
	struct ExtensionEditors::Inputs
	{
		struct Input
		{
			Input() = default;
			~Input() { removeFiles(temporary); }
			Input(const Input&) = delete;
			Input& operator=(const Input&) = delete;
			Input(Input&&) = delete;
			Input& operator=(Input&&) = delete;

			Json settings;
			MediaFile source;
			plugin::MusicalContent musical;
			std::vector<OfflineProcess> before; // the clip's processes before the extension
			OfflineMediaMap media;              // the files of the paste processes among them
			std::vector<std::string> temporary; // what they render, while the instance lives

			// What the plugin saves before anyone edited anything, which settings without edits mean. The first
			// instance fills it on the plugin job thread (make): read it only there, in a later job, or after one.
			std::shared_ptr<std::vector<uint8_t>> unedited = std::make_shared<std::vector<uint8_t>>();
		};

		std::mutex mutex;
		std::map<std::string, std::shared_ptr<Input>> inputs;

		// ponytail: the processes before it render on the plugin job thread, so other plugins wait for a long clip's
		// pitch shift; keep the rendering with the project if that matters.
		std::unique_ptr<plugin::Plugin> make(Engine& engine, const std::string& id, plugin::Host& host)
		{
			std::shared_ptr<Input> input;
			plugin::MusicalContent musical;
			{
				const std::scoped_lock lock(mutex);
				input = inputs.at(id);
				musical = input->musical;
			}
			MediaFile file = input->source;
			if (!input->before.empty())
			{
				NoJob job;
				file = renderProcesses(engine, job, input->source, input->before,
					std::filesystem::temp_directory_path() / "gnubase" / "extensions", input->temporary, input->media);
			}
			std::unique_ptr<plugin::remote::RemotePlugin> plugin =
				engine.pluginHosts().loadHere(pluginOf(engine, input->settings), &host);
			openSource(*plugin, file);
			if (auto* access = plugin::extension<plugin::RandomAccess>(*plugin); access != nullptr)
				static_cast<void>(access->setMusicalContent(musical));
			// Before the edits, as an undo can take them all away while the editor is open.
			if (auto* state = plugin::extension<plugin::State>(*plugin); state != nullptr && input->unedited->empty())
				if (!state->saveState(*input->unedited, plugin::StateContext::Project))
					input->unedited->clear();
			loadEdits(*plugin, editsOf(input->settings));
			return plugin;
		}
	};

	struct ExtensionEditors::Session
	{
		// The edits an edit's job is about to bring into the project, so that sync knows them.
		struct Saved
		{
			std::mutex mutex;
			std::optional<std::string> state;
		};

		RenderSlot slot;    // its id is the clip's
		std::string plugin; // the extension's
		std::shared_ptr<Inputs::Input> input;
		ObjectId event = 0; // the event the editor was opened for, or 0 for the first one that plays the clip
		plugin::MusicalContent musical;
		std::string stored; // the edits the project has, as base64
		std::shared_ptr<Saved> saved = std::make_shared<Saved>();
		bool saving = false;  // a job is on its edits
		bool again = false;   // and there are newer ones
		bool closing = false; // it ends once its edits are saved
	};

	ExtensionEditors::ExtensionEditors(ProjectModel& model, Engine& engine)
		: m_model(model), m_engine(engine), m_inputs(std::make_shared<Inputs>())
	{
		m_instances = std::make_unique<plugins::SlotInstances>(
			engine.pluginHosts(),
			[&engine, posted = m_posted]
			{
				if (!posted->exchange(true))
					engine.post("extension.update");
			},
			[](uint64_t) { return true; }, plugins::SlotInstances::Factory{},
			[&engine, inputs = m_inputs](const std::string& id, plugin::Host& host)
			{ return inputs->make(engine, id, host); }, nullptr, std::function<bool(const std::string&)>{},
			[&engine](const plugin::PlaybackRequest& request)
			{
				Json parameters;
				switch (request.action)
				{
				case plugin::PlaybackAction::Start:
					parameters = {{"action", "start"}};
					break;
				case plugin::PlaybackAction::Stop:
					parameters = {{"action", "stop"}};
					break;
				case plugin::PlaybackAction::SetPosition:
					parameters = {{"action", "setPosition"}, {"seconds", request.position}};
					break;
				case plugin::PlaybackAction::SetCycleRange:
					parameters = {
						{"action", "setCycleRange"}, {"seconds", request.position}, {"duration", request.duration}};
					break;
				case plugin::PlaybackAction::EnableCycle:
					parameters = {{"action", "enableCycle"}, {"enable", request.enable}};
					break;
				}
				engine.post("extension.playback", std::move(parameters));
			});
	}

	ExtensionEditors::~ExtensionEditors() = default;

	plugins::SlotInstances::PendingEditor ExtensionEditors::open(
		const Clip& clip, ObjectId event, double scale, const std::optional<plugin::EditorArea>& area)
	{
		m_opened = m_model.openedRevision();
		const Project& project = m_model.project();
		std::shared_ptr<Session>& session = m_sessions[clip.id];
		if (!session)
		{
			const Json settings = Json::parse(extensionOf(clip)->settings);
			auto input = std::make_shared<Inputs::Input>();
			input->settings = settings;
			input->source = project.media.at(clip.sourceMedia);
			input->musical = musicalContentOf(project, clipStartSeconds(project, clip.id, event));
			for (const OfflineProcess& process : clip.processes)
				if (!process.bypass && process.type != g_extensionProcess)
					input->before.push_back(process);
			input->media = offlineMedia(project, input->before);
			session = std::make_shared<Session>();
			session->plugin = settings.at("plugin").get<std::string>();
			session->stored = settings.at("state").get<std::string>();
			session->slot.id = clip.id;
			session->slot.active = false; // it only shows the editor: the clip plays the rendered file
			session->event = event;
			session->musical = input->musical;
			session->slot.plugin = "extension:" + std::to_string(clip.id) + ":" + std::to_string(m_generation);
			session->input = input;
			const std::scoped_lock lock(m_inputs->mutex);
			m_inputs->inputs[session->slot.plugin] = std::move(input);
		}
		else if (event != 0 && event != session->event)
		{
			session->event = event;
			const plugin::MusicalContent musical = musicalContentOf(project, clipStartSeconds(project, clip.id, event));
			if (session->musical != musical)
			{
				session->musical = musical;
				{
					const std::scoped_lock lock(m_inputs->mutex);
					if (const auto found = m_inputs->inputs.find(session->slot.plugin); found != m_inputs->inputs.end())
						found->second->musical = musical;
				}
				m_instances->setMusicalContent(session->slot.id, musical);
			}
		}
		session->closing = false;
		updateInstances();
		return m_instances->openEditor(clip.id, false, scale * editorScaleFactor(m_engine, session->plugin), area,
			allowsWindowResize(m_engine, session->plugin));
	}

	void ExtensionEditors::setScale(const std::string& plugin, double scale)
	{
		for (const auto& [clip, session] : m_sessions)
			if (session->plugin == plugin)
				m_instances->setEditorScale(session->slot.plugin, scale);
	}

	void ExtensionEditors::place(ObjectId clip, const std::optional<plugin::EditorArea>& area)
	{
		if (m_sessions.count(clip) != 0)
			m_instances->dockEditor(clip, area);
	}

	bool ExtensionEditors::has(ObjectId clip, uint64_t instance) const
	{
		return m_sessions.count(clip) != 0 && m_instances->slotGeneration(clip) == instance;
	}

	std::string ExtensionEditors::problem(ObjectId clip) const
	{
		return m_instances->problem(clip).error;
	}

	void ExtensionEditors::updateInstances()
	{
		std::vector<plugins::SlotInstances::Wanted> wanted;
		std::set<std::string> used;
		for (const auto& [clip, session] : m_sessions)
		{
			wanted.push_back({&session->slot, 2, false, nullptr});
			used.insert(session->slot.plugin);
		}
		m_instances->update(wanted, 48000.0, g_block);
		m_instances->retire(++m_generation);
		const std::scoped_lock lock(m_inputs->mutex);
		for (auto input = m_inputs->inputs.begin(); input != m_inputs->inputs.end();)
			input = used.count(input->first) != 0 ? std::next(input) : m_inputs->inputs.erase(input);
	}

	void ExtensionEditors::save(Session& session)
	{
		if (session.saving)
		{
			session.again = true;
			return;
		}
		const auto clip = m_model.project().clips.find(session.slot.id);
		if (clip == m_model.project().clips.end() || extensionOf(clip->second) == nullptr)
			return;
		session.saving = true;
		plugins::SlotInstances::PendingSave pending =
			m_instances->saveState(session.slot.id, plugin::StateContext::Project);
		auto edits = std::make_shared<std::future<plugins::SlotInstances::StateResult>>(std::move(pending.result));
		m_engine.startJob("extension.edit",
			[&engine = m_engine, edits, input = session.input, saved = session.saved, stored = session.stored,
				id = session.slot.id, instance = pending.generation, media = clip->second.media,
				referenced = offlineMedia(m_model.project(), clip->second.processes),
				source = m_model.project().media.at(clip->second.sourceMedia), stack = clip->second.processes,
				folder = m_model.writeFolder(), musical = session.musical](JobContext& job) mutable
			{
				const auto finish = [&job, id, instance]
				{ job.command("extension.finishEdit", {{"clip", id}, {"instance", instance}}); };
				Json result = {{"clip", id}, {"media", media}};
				try
				{
					const plugins::SlotInstances::StateResult state = edits->get();
					if (!state.ok)
						throw std::runtime_error("the extension can't save its edits");
					const std::string text = toBase64(state.data);
					// A clip that nobody edited yet, on a track with an extension, has no edits stored.
					if (text != stored && !(stored.empty() && state.data == *input->unedited))
					{
						{
							const std::scoped_lock lock(saved->mutex);
							saved->state = text;
						}
						Json settings = Json::parse(stack.back().settings);
						settings["state"] = text;
						stack.back().settings = settings.dump();
						result = renderClip(engine, job, source, std::move(stack), folder,
							{{"clip", id}, {"expectedMedia", media}}, referenced, nullptr, &musical);
					}
				}
				catch (...)
				{
					finish();
					throw;
				}
				finish();
				return result;
			});
	}

	void ExtensionEditors::finish(ObjectId clip, uint64_t instance)
	{
		if (!has(clip, instance))
			return;
		const auto found = m_sessions.find(clip);
		Session& session = *found->second;
		session.saving = false;
		if (std::exchange(session.again, false))
		{
			save(session);
		}
		else if (session.closing)
		{
			m_sessions.erase(found);
			updateInstances();
		}
	}

	void ExtensionEditors::close(ObjectId clip, bool discard)
	{
		const auto found = m_sessions.find(clip);
		if (found == m_sessions.end())
			return;
		if (!discard)
		{
			found->second->closing = true;
			save(*found->second);
			if (found->second->saving)
				return; // finish ends it
		}
		m_sessions.erase(found);
		updateInstances();
	}

	void ExtensionEditors::update()
	{
		*m_posted = false; // before what follows: a plugin that reports something meanwhile posts again
		if (m_instances->takeStateDirty())
			for (const auto& [clip, session] : m_sessions)
				save(*session);
	}

	void ExtensionEditors::announceClosed(CommandContext& context)
	{
		for (const plugins::SlotInstances::EditorEvent& event : m_instances->takeEditorEvents())
		{
			if (event.kind == plugins::SlotInstances::EditorEvent::Kind::Pressed)
				context.emit("extension.editorPressed", {{"clip", event.slot}});
			if (event.kind != plugins::SlotInstances::EditorEvent::Kind::Closed)
				continue;
			context.emit("extension.editorClosed", {{"clip", event.slot}});
			// A plugin that failed has no edits to save any more, and the next editor needs another one.
			const std::vector<uint64_t> failed = m_instances->failedSlots();
			close(event.slot, std::find(failed.begin(), failed.end(), event.slot) != failed.end());
		}
	}

	void ExtensionEditors::sync(const Project& project, uint64_t opened)
	{
		bool ended = false;
		for (auto each = m_sessions.begin(); each != m_sessions.end();)
		{
			Session& session = *each->second;
			const auto clip = project.clips.find(each->first);
			const OfflineProcess* extension =
				opened == m_opened && clip != project.clips.end() ? extensionOf(clip->second) : nullptr;
			const Json settings = extension != nullptr ? Json::parse(extension->settings) : Json::object();
			if (settings.value("plugin", std::string()) != session.plugin)
			{
				each = m_sessions.erase(each);
				ended = true;
				continue;
			}
			const plugin::MusicalContent musical =
				musicalContentOf(project, clipStartSeconds(project, each->first, session.event));
			if (session.musical != musical)
			{
				session.musical = musical;
				{
					const std::scoped_lock lock(m_inputs->mutex);
					if (const auto found = m_inputs->inputs.find(session.slot.plugin); found != m_inputs->inputs.end())
						found->second->musical = musical;
				}
				m_instances->setMusicalContent(session.slot.id, musical);
			}
			++each;
			const auto state = settings.at("state").get<std::string>();
			if (state == session.stored)
				continue;
			session.stored = state;
			const std::scoped_lock lock(session.saved->mutex);
			if (state != session.saved->state) // an undo or redo, rather than the plugin's own edit
				// The plugin may not be made yet, and what it saves without edits not known: the job reads that.
				m_instances->restoreState(session.slot.id,
					state.empty() ? session.input->unedited
								  : std::make_shared<const std::vector<uint8_t>>(
										fromBase64(state).value_or(std::vector<uint8_t>())));
			session.saved->state.reset();
		}
		if (ended)
			updateInstances();
	}

	// ---- Commands ----

	void registerExtensionCommands(ProjectModel& model, Engine& engine)
	{
		const Json integer = {{"type", "integer"}};
		const Json jobResult = objectSchema({{"job", Jobs::schema()}}, {"job"});
		const Json sharedCopies = {{"type", "string"}, {"enum", {"newVersion", "all"}}};
		const Json clipOnly = objectSchema({{"clip", integer}}, {"clip"});
		const Json boolean = {{"type", "boolean"}};
		const Json editorSchema = objectSchema(
			{{"clip", integer}, {"width", integer}, {"height", integer}, {"docked", boolean}, {"open", boolean}},
			{"clip", "width", "height", "docked", "open"});
		const Json size = {{"type", "integer"}, {"minimum", 1}, {"maximum", 100000}};
		const Json place = {{"type", "integer"}, {"minimum", -1000000}, {"maximum", 1000000}};
		const Json areaSchema = objectSchema(
			{{"x", place}, {"y", place}, {"width", size}, {"height", size}}, {"x", "y", "width", "height"});
		const std::string jobText =
			" Runs as a cancellable job whose result has clip, media (the file the clip plays now) and processes, as "
			"one undo step. Give the clip, or an audio event that plays it, and with an event that shares the clip "
			"sharedCopies, as for clip.addProcess, which also has the rules for locked events and frozen tracks.";

		engine.registerCommand(
			{"extension.set", 1,
				"Activates an extension for a clip (reference manual pp. 703-704): plugin, an ARA plugin from "
				"plugins.get (its features have ara:supported), edits the clip's audio in its editor "
				"(extension.openEditor), and the clip plays the edited audio, rendered into a new 32-bit float WAV "
				"file "
				"in the media folder. The extension is the last process of the clip's processes, of the type extension "
				"with the settings plugin, name and state (its edits, base64); those before it stay and can't be "
				"changed "
				"until it is removed. Replaces another extension and its edits. clip.makeProcessingPermanent makes it "
				"permanent." +
					jobText,
				objectSchema({{"clip", integer}, {"event", integer}, {"sharedCopies", sharedCopies},
								 {"plugin", {{"type", "string"}, {"minLength", 1}}}},
					{"plugin"}),
				jobResult, false},
			[&model, &engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const Clip& clip = clipOf(model.project(), parameters);
				const Json plugin = extensionPlugin(engine, parameters.at("plugin").get<std::string>());
				requireOwnExtension(model.project(), clip, newVersionEvent(parameters));
				std::vector<OfflineProcess> stack = clip.processes;
				if (const OfflineProcess* extension = extensionOf(clip))
				{
					require(Json::parse(extension->settings).at("plugin") != plugin.at("id"),
						"the clip already has the extension " + plugin.at("name").get<std::string>());
					stack.pop_back();
				}
				OfflineProcess process;
				process.type = g_extensionProcess;
				process.end = {
					static_cast<double>(
						model.project().media.at(clip.sourceMedia != 0 ? clip.sourceMedia : clip.media).length),
					0, 0.0};
				process.settings =
					normalizedExtensionSettings({{"plugin", plugin.at("id")}, {"name", plugin.at("name")}}).dump();
				stack.push_back(std::move(process));
				return startProcessing(model, engine, context, clip, std::move(stack), true);
			});

		engine.registerCommand(
			{"extension.remove", 1,
				"Removes a clip's extension with its edits (reference manual pp. 704-705): the clip plays what its "
				"other "
				"processes make of its original audio again, or the original file." +
					jobText,
				objectSchema({{"clip", integer}, {"event", integer}, {"sharedCopies", sharedCopies}}), jobResult,
				false},
			[&model, &engine](CommandContext& context)
			{
				const Clip& clip = clipOf(model.project(), context.parameters());
				require(extensionOf(clip) != nullptr, "the clip has no extension");
				requireOwnExtension(model.project(), clip, newVersionEvent(context.parameters()));
				std::vector<OfflineProcess> stack = clip.processes;
				stack.pop_back();
				return startProcessing(model, engine, context, clip, std::move(stack), true);
			});

		engine.registerCommand(
			{"extension.openEditor", 1,
				"Opens the editor of a clip's extension (reference manual pp. 707-708) in a window of its own as a "
				"job. "
				"Give the clip or an audio event that plays it; with an event, its place in the project positions the "
				"musical context that the plug-in sees, else the first event that plays the clip does. scale is the UI "
				"scale (the user setting ui.scale by default), on top of the scale of the monitor and the plug-in's "
				"own "
				"(plugin.setEditorScale). What the user "
				"edits there is saved with the project and rendered into a new file that the clip plays, each time as "
				"a "
				"job extension.edit and an undo step; undo and redo give the plugin the edits back that the project "
				"then "
				"has. The job's result is the editor's size, and open, false if it closed before it was open, as when "
				"the extension was removed meanwhile; else extension.editorOpened follows; an editor that is "
				"open "
				"stays, without the event. The editor closes when its window is closed (extension.editorClosed), the "
				"extension or its clip is gone or another project opens. With area, a part of the desktop in its "
				"pixels (on macOS in points from the primary monitor's upper left corner), a new editor has no window "
				"of its own but covers it, as in the project window's lower zone, "
				"and "
				"docked says whether it does: only on Windows and macOS so far (extension.placeEditor). "
				"extension.editorPressed follows each time a mouse button goes down in the editor.",
				objectSchema({{"clip", integer}, {"event", integer},
					{"scale", {{"type", "number"}, {"exclusiveMinimum", 0}}}, {"area", areaSchema}}),
				jobResult, false},
			[&model, &engine](CommandContext& context)
			{
				const Clip& clip = clipOf(model.project(), context.parameters());
				require(extensionOf(clip) != nullptr, "the clip has no extension");
				const double scale = context.parameters().value("scale", engine.setting("ui.scale").get<double>());
				require(std::isfinite(scale), "scale must be positive");
				// First what happened to the last editor, such as a crash just now.
				model.extensionEditors().announceClosed(context);
				const ObjectId event = context.parameters().value("event", ObjectId{0});
				plugins::SlotInstances::PendingEditor pending =
					model.extensionEditors().open(clip, event, scale, areaOf(context.parameters()));
				auto opening =
					std::make_shared<std::future<plugins::SlotInstances::EditorResult>>(std::move(pending.result));
				return engine.startJob("extension.openEditor",
					[opening, id = clip.id, instance = pending.generation](JobContext& job)
					{
						const plugins::SlotInstances::EditorResult editor = opening->get();
						Json parameters = {{"clip", id}, {"width", editor.width}, {"height", editor.height},
							{"docked", editor.docked}, {"open", true}};
						if (editor.ok && !editor.changed)
							return parameters;
						parameters.erase("open");
						parameters["instance"] = instance;
						parameters["error"] = editor.ok ? "" : editor.error;
						return job.command("extension.finishOpenEditor", parameters);
					});
			});

		engine.registerCommand(
			{"extension.finishOpenEditor", 1,
				"Internal end of extension.openEditor's job: announces extension.editorOpened, or "
				"with an error ends the "
				"plugin and fails with it, unless the editor was closed meanwhile. Engine-posted work only.",
				objectSchema({{"clip", integer}, {"instance", integer}, {"width", integer}, {"height", integer},
								 {"docked", boolean}, {"error", {{"type", "string"}}}},
					{"clip", "instance", "width", "height", "docked", "error"}),
				editorSchema, false},
			[&model](CommandContext& context)
			{
				require(context.internal(), "only a job can end opening an editor");
				Json editor = context.parameters();
				const auto clip = editor.at("clip").get<ObjectId>();
				const auto error = editor.at("error").get<std::string>();
				// It may have closed meanwhile, and another one opened.
				const bool current = model.extensionEditors().has(clip, editor.at("instance").get<uint64_t>());
				editor.erase("error");
				editor.erase("instance");
				if (current && !error.empty())
				{
					const std::string problem = model.extensionEditors().problem(clip);
					model.extensionEditors().close(clip, true);
					throw CommandError(problem.empty() ? error : problem);
				}
				editor["open"] = current;
				if (current)
					context.emit("extension.editorOpened", editor);
				return editor;
			});

		engine.registerCommand(
			{"extension.placeEditor", 1,
				"Puts the open editor of a clip's extension over an area of the desktop, in its pixels (on "
				"macOS in points from the primary monitor's upper left corner), without a title "
				"bar or borders, as the project window's lower zone does (reference manual pp. 707-708), or without "
				"area makes it a window of its own again. An editor that can be resized gets the area's size. Does "
				"nothing if the editor isn't open or can't be docked "
				"(extension.openEditor's docked).",
				objectSchema({{"clip", integer}, {"area", areaSchema}}, {"clip"}), clipOnly, false},
			[&model](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const auto clip = parameters.at("clip").get<ObjectId>();
				model.extensionEditors().place(clip, areaOf(parameters));
				return Json{{"clip", clip}};
			});

		engine.registerCommand({"extension.closeEditor", 1,
								   "Closes the editor of a clip's extension, once its last edits are saved: "
								   "extension.editorClosed follows. "
								   "Does nothing if it isn't open.",
								   clipOnly, clipOnly, false},
			[&model](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				model.extensionEditors().close(parameters.at("clip").get<ObjectId>(), false);
				return parameters;
			});

		engine.registerCommand(
			{"extension.finishEdit", 1, "Internal end of an extension.edit job. Engine-posted work only.",
				objectSchema({{"clip", integer}, {"instance", integer}}, {"clip", "instance"}), {{"type", "object"}},
				false},
			[&model](CommandContext& context)
			{
				require(context.internal(), "only a job can end an edit");
				const Json& parameters = context.parameters();
				model.extensionEditors().finish(
					parameters.at("clip").get<ObjectId>(), parameters.at("instance").get<uint64_t>());
				return Json::object();
			});

		engine.registerCommand(
			{"extension.playback", 1,
				"Internal: carries a playback request from an open extension editor to the transport (reference manual "
				"p. 708): start playback, stop, set the playback position (seconds), set the cycle range (seconds and "
				"duration) or enable the cycle. Engine-posted work only.",
				objectSchema({{"action",
								  {{"type", "string"},
									  {"enum", {"start", "stop", "setPosition", "setCycleRange", "enableCycle"}}}},
								 {"seconds", {{"type", "number"}}}, {"duration", {{"type", "number"}}},
								 {"enable", {{"type", "boolean"}}}},
					{"action"}),
				{{"type", "object"}}, false},
			[&model](CommandContext& context)
			{
				require(context.internal(), "only the engine can carry an extension's playback request");
				const Json& parameters = context.parameters();
				const std::string action = parameters.at("action").get<std::string>();
				const double sampleRate = model.project().sampleRate;
				const auto samplesOf = [sampleRate](double seconds)
				{
					require(std::isfinite(seconds), "a playback position must be a finite number of seconds");
					return std::clamp<int64_t>(
						static_cast<int64_t>(std::llround(seconds * sampleRate)), 0, time::g_maxPosition);
				};
				if (action == "start")
				{
					context.call("transport.play");
				}
				else if (action == "stop")
				{
					context.call("transport.stop");
				}
				else if (action == "setPosition")
				{
					context.call("transport.locate", {{"position", samplesOf(parameters.at("seconds").get<double>())}});
				}
				else if (action == "setCycleRange")
				{
					const double start = parameters.at("seconds").get<double>();
					const double duration = parameters.at("duration").get<double>();
					const int64_t left = samplesOf(start);
					const int64_t right = samplesOf(start + duration);
					context.call("transport.set", {{"left", left}, {"right", right}});
				}
				else if (action == "enableCycle")
				{
					context.call("transport.set", {{"cycle", parameters.at("enable").get<bool>()}});
				}
				return Json::object();
			});

		engine.registerCommand(
			{"extension.update", 1,
				"Takes the edits that the plugins of open extension editors reported, each saved and rendered by a job "
				"extension.edit. The engine runs it on its own.",
				objectSchema(Json::object()), {{"type", "object"}}, false},
			[&model](CommandContext&)
			{
				model.extensionEditors().update();
				return Json::object();
			});
	}
}
