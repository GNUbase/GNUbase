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
#include "plugin/sourceedits.h"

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
		void openSources(plugin::Plugin& plugin, const std::vector<MediaFile>& files, bool editing)
		{
			auto* access = plugin::extension<plugin::RandomAccess>(plugin);
			if (access == nullptr)
				throw std::runtime_error("the plugin can't be used as an extension");
			std::vector<plugin::AudioSource> sources;
			sources.reserve(files.size());
			for (const MediaFile& file : files)
				// The ids only have to differ within an editor: the plugin's host knows which one a clip's edits had.
				sources.push_back({sources.empty() ? "audio" : "audio-" + std::to_string(sources.size() + 1),
					std::filesystem::u8path(file.path).stem().u8string(), file.path, file.sampleRate,
					static_cast<uint32_t>(file.channels), static_cast<uint64_t>(file.length)});
			if (!access->openAudioSources(sources, editing))
				throw std::runtime_error("the extension can't open the audio");
		}

		// The edits of each of count clips in a plugin's state; empty if it is none.
		std::vector<std::vector<uint8_t>> editsOfEach(const std::vector<uint8_t>& state, size_t count)
		{
			if (count == 1)
				return {state};
			return plugin::unpackEdits(state.data(), state.size(), count).value_or(std::vector<std::vector<uint8_t>>());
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
				area.at("width").get<uint32_t>(), area.at("height").get<uint32_t>(), area.value("window", uint64_t{0})};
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
					openSources(plugin, {input}, false);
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
		// The audio of one of the editor's clips.
		struct Audio
		{
			Json settings;
			MediaFile source;
			std::vector<OfflineProcess> before; // the clip's processes before the extension
			OfflineMediaMap media;              // the files of the paste processes among them
		};

		struct Input
		{
			Input() = default;
			~Input() { removeFiles(temporary); }
			Input(const Input&) = delete;
			Input& operator=(const Input&) = delete;
			Input(Input&&) = delete;
			Input& operator=(Input&&) = delete;

			std::vector<Audio> clips;
			plugin::MusicalContent musical;
			std::vector<std::string> temporary; // what they render, while the instance lives

			// What the plugin saves for each clip before anyone edited anything, which settings without edits mean.
			// The first instance fills it on the plugin job thread (make): read it only there, in a later job, or
			// after one.
			std::vector<std::vector<uint8_t>> unedited;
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
			std::vector<MediaFile> files;
			for (const Audio& audio : input->clips)
			{
				files.push_back(audio.source);
				if (audio.before.empty())
					continue;
				NoJob job;
				std::vector<OfflineProcess> before = audio.before;
				std::vector<std::string> written;
				struct Keep // also when the rendering throws
				{
					std::vector<std::string>& all;
					std::vector<std::string>& files;
					~Keep() { all.insert(all.end(), files.begin(), files.end()); }
				};
				const Keep keep{input->temporary, written};
				files.back() = renderProcesses(engine, job, audio.source, before,
					std::filesystem::temp_directory_path() / "gnubase" / "extensions", written, audio.media);
			}
			std::unique_ptr<plugin::remote::RemotePlugin> plugin = engine.pluginHosts().loadHere(
				pluginOf(engine, input->clips.front().settings), &host, plugins::BlockDeadlines::Lenient);
			openSources(*plugin, files, true);
			if (auto* access = plugin::extension<plugin::RandomAccess>(*plugin); access != nullptr)
				static_cast<void>(access->setMusicalContent(musical));
			// Before the edits, as an undo can take them all away while the editor is open.
			if (auto* state = plugin::extension<plugin::State>(*plugin); state != nullptr && input->unedited.empty())
			{
				std::vector<uint8_t> saved;
				if (state->saveState(saved, plugin::StateContext::Project))
					input->unedited = editsOfEach(saved, files.size());
			}
			input->unedited.resize(files.size());
			std::vector<std::vector<uint8_t>> edits;
			for (const Audio& audio : input->clips)
				edits.push_back(editsOf(audio.settings));
			if (std::any_of(edits.begin(), edits.end(), [](const std::vector<uint8_t>& each) { return !each.empty(); }))
				loadEdits(*plugin, edits.size() == 1 ? edits.front() : plugin::packEdits(edits));
			return plugin;
		}
	};

	struct ExtensionEditors::Session
	{
		struct Member
		{
			ObjectId clip = 0;
			ObjectId event = 0; // the event the editor was opened for, or 0 for the first one that plays the clip
			std::string stored; // the edits the project has, as base64
		};
		// The edits an edit's job is about to bring into the project, for each clip, so that sync knows them.
		struct Saved
		{
			std::mutex mutex;
			std::vector<std::optional<std::string>> states;
		};

		RenderSlot slot;
		std::string plugin; // the extension's
		std::vector<Member> clips;
		std::shared_ptr<Inputs::Input> input;
		plugin::MusicalContent musical;
		std::shared_ptr<Saved> saved = std::make_shared<Saved>();
		bool saving = false;  // a job is on its edits
		bool again = false;   // and there are newer ones
		bool closing = false; // it ends once its edits are saved

		bool has(ObjectId clip) const
		{
			return std::any_of(clips.begin(), clips.end(), [clip](const Member& each) { return each.clip == clip; });
		}
		bool shares(const Session& other) const
		{
			return std::any_of(
				clips.begin(), clips.end(), [&other](const Member& each) { return other.has(each.clip); });
		}
		// The musical context with the places of its clips, the first of which is where the plugin's time starts.
		plugin::MusicalContent musicalOf(const Project& project) const
		{
			std::vector<double> places;
			places.reserve(clips.size());
			for (const Member& each : clips)
				places.push_back(clipStartSeconds(project, each.clip, each.event));
			plugin::MusicalContent content = musicalContentOf(project, places.front());
			if (places.size() > 1)
				content.places = std::move(places);
			return content;
		}
	};

	ExtensionEditors::ExtensionEditors(ProjectModel& model, Engine& engine)
		: m_model(model), m_engine(engine), m_inputs(std::make_shared<Inputs>()),
		  m_preview(std::make_shared<ExtensionPreview>(
			  [this]
			  {
				  if (m_instances)
					  m_instances->wake();
			  }))
	{
		m_instances = std::make_unique<plugins::SlotInstances>(
			engine.pluginHosts(),
			[&engine, posted = m_posted]
			{
				if (!posted->exchange(true))
					engine.post("extension.update");
			},
			[preview = m_preview](uint64_t generation) { return preview->retired(generation); },
			plugins::SlotInstances::Factory{}, [&engine, inputs = m_inputs](const std::string& id, plugin::Host& host)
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

	ExtensionEditors::Opening ExtensionEditors::open(
		const std::vector<Audio>& audio, double scale, const std::optional<plugin::EditorArea>& area)
	{
		m_opened = m_model.openedRevision();
		const auto same = [&audio](const Session& session)
		{
			return session.clips.size() == audio.size() &&
				std::all_of(
					audio.begin(), audio.end(), [&session](const Audio& each) { return session.has(each.clip); });
		};
		const auto found = std::find_if(m_sessions.rbegin(), m_sessions.rend(),
			[&](const auto& each) { return each.second->has(audio.front().clip); });
		std::shared_ptr<Session> session;
		if (found != m_sessions.rend() && same(*found->second))
		{
			session = found->second;
			for (Session::Member& member : session->clips)
				for (const Audio& each : audio)
					if (each.clip == member.clip && each.event != 0)
						member.event = each.event;
			follow(*session);
		}
		else
		{
			// The clips are in one editor at a time. Those that close save their last edits, which reach this one as an
			// undo does.
			std::vector<uint64_t> others;
			for (const auto& other : m_sessions)
				if (!other.second->closing &&
					std::any_of(audio.begin(), audio.end(),
						[&other](const Audio& each) { return other.second->has(each.clip); }))
					others.push_back(other.first);
			for (const uint64_t other : others)
				end(other, false);
			session = make(audio);
		}
		session->closing = false;
		std::vector<ObjectId>& clips = m_editorClips[session->slot.id]; // gone if its editor closed before
		clips.clear();
		for (const Session::Member& each : session->clips)
			clips.push_back(each.clip);
		updateInstances();
		return {session->slot.id, session->clips.front().clip,
			m_instances
				->openEditor(session->slot.id, false, scale * editorScaleFactor(m_engine, session->plugin), area,
					allowsWindowResize(m_engine, session->plugin))
				.result};
	}

	std::shared_ptr<ExtensionEditors::Session> ExtensionEditors::make(const std::vector<Audio>& audio)
	{
		const Project& project = m_model.project();
		auto input = std::make_shared<Inputs::Input>();
		auto session = std::make_shared<Session>();
		for (const Audio& each : audio)
		{
			const Clip& clip = project.clips.at(each.clip);
			Inputs::Audio one;
			one.settings = Json::parse(extensionOf(clip)->settings);
			one.source = project.media.at(clip.sourceMedia);
			for (const OfflineProcess& process : clip.processes)
				if (!process.bypass && process.type != g_extensionProcess)
					one.before.push_back(process);
			one.media = offlineMedia(project, one.before);
			session->clips.push_back({each.clip, each.event, one.settings.at("state").get<std::string>()});
			input->clips.push_back(std::move(one));
		}
		session->plugin = input->clips.front().settings.at("plugin").get<std::string>();
		session->saved->states.resize(session->clips.size());
		session->musical = session->musicalOf(project);
		input->musical = session->musical;
		session->slot.id = ++m_lastSession;
		session->slot.plugin = "extension:" + std::to_string(session->slot.id);
		session->input = input;
		m_sessions[session->slot.id] = session;
		const std::scoped_lock lock(m_inputs->mutex);
		m_inputs->inputs[session->slot.plugin] = std::move(input);
		return session;
	}

	void ExtensionEditors::follow(Session& session)
	{
		plugin::MusicalContent musical = session.musicalOf(m_model.project());
		if (session.musical == musical)
			return;
		session.musical = musical;
		{
			const std::scoped_lock lock(m_inputs->mutex);
			if (const auto found = m_inputs->inputs.find(session.slot.plugin); found != m_inputs->inputs.end())
				found->second->musical = musical;
		}
		m_instances->setMusicalContent(session.slot.id, std::move(musical));
	}

	std::shared_ptr<ExtensionEditors::Session> ExtensionEditors::sessionOf(ObjectId clip) const
	{
		const auto found = std::find_if(m_sessions.rbegin(), m_sessions.rend(),
			[clip](const auto& each) { return !each.second->closing && each.second->has(clip); });
		return found != m_sessions.rend() ? found->second : nullptr;
	}

	void ExtensionEditors::setScale(const std::string& plugin, double scale)
	{
		for (const auto& [id, session] : m_sessions)
			if (session->plugin == plugin)
				m_instances->setEditorScale(session->slot.plugin, scale);
	}

	void ExtensionEditors::place(ObjectId clip, const std::optional<plugin::EditorArea>& area)
	{
		if (const std::shared_ptr<Session> session = sessionOf(clip))
			m_instances->dockEditor(session->slot.id, area);
	}

	std::string ExtensionEditors::problem(uint64_t session) const
	{
		return m_instances->problem(session).error;
	}

	void ExtensionEditors::updateInstances()
	{
		const double sampleRate = m_preview->sampleRate();
		const uint32_t blockSize = m_preview->blockSize();
		std::vector<plugins::SlotInstances::Wanted> wanted;
		std::set<std::string> used;
		for (const auto& [id, session] : m_sessions)
		{
			session->slot.active = sampleRate > 0.0; // so that it hears where the transport is
			wanted.push_back({&session->slot, 2, false, nullptr});
			used.insert(session->slot.plugin);
		}
		m_instances->update(wanted, sampleRate, blockSize);
		const double projectRate = m_model.project().sampleRate;
		std::vector<ExtensionPreview::Plugin> playing;
		for (const auto& [id, session] : m_sessions)
			if (std::shared_ptr<plugins::PluginSlot> processor = m_instances->processor(id))
				playing.push_back({std::move(processor),
					static_cast<time::Samples>(std::llround(session->musical.startSeconds * projectRate))});
		m_preview->play(std::move(playing), ++m_generation);
		m_instances->retire(m_generation);
		m_format = {sampleRate, blockSize};
		const std::scoped_lock lock(m_inputs->mutex);
		for (auto input = m_inputs->inputs.begin(); input != m_inputs->inputs.end();)
			input = used.count(input->first) != 0 ? std::next(input) : m_inputs->inputs.erase(input);
	}

	void ExtensionEditors::save(Session& session)
	{
		// One edit of a clip after the other, also of one that another editor has that still closes.
		if (session.saving ||
			std::any_of(m_sessions.begin(), m_sessions.end(), [&session](const auto& each)
				{ return each.second.get() != &session && each.second->saving && each.second->shares(session); }))
		{
			session.again = true;
			return;
		}
		const Project& project = m_model.project();
		struct Edited
		{
			ObjectId id = 0;
			std::string stored;
			ObjectId media = 0;
			MediaFile source;
			std::vector<OfflineProcess> stack;
			OfflineMediaMap referenced;
			plugin::MusicalContent musical;
		};
		std::vector<Edited> clips;
		for (size_t i = 0; i < session.clips.size(); ++i)
		{
			const auto clip = project.clips.find(session.clips[i].clip);
			if (clip == project.clips.end() || extensionOf(clip->second) == nullptr)
				return;
			Edited edited{clip->first, session.clips[i].stored, clip->second.media,
				project.media.at(clip->second.sourceMedia), clip->second.processes,
				offlineMedia(project, clip->second.processes), session.musical};
			// It renders on its own, at the start of the plugin's time.
			if (!edited.musical.places.empty())
				edited.musical.startSeconds = edited.musical.places[i];
			edited.musical.places.clear();
			clips.push_back(std::move(edited));
		}
		session.saving = true;
		auto edits = std::make_shared<std::future<plugins::SlotInstances::StateResult>>(
			m_instances->saveState(session.slot.id, plugin::StateContext::Project).result);
		m_engine.startJob("extension.edit",
			[&engine = m_engine, edits, input = session.input, saved = session.saved, id = session.slot.id,
				clips = std::move(clips), folder = m_model.writeFolder()](JobContext& job) mutable
			{
				Json result = {{"clip", clips.front().id}, {"media", clips.front().media}, {"clips", Json::array()}};
				std::vector<std::string> written; // of all clips, for when it fails
				try
				{
					const plugins::SlotInstances::StateResult state = edits->get();
					const std::vector<std::vector<uint8_t>> each =
						state.ok ? editsOfEach(state.data, clips.size()) : std::vector<std::vector<uint8_t>>();
					if (each.empty())
						throw std::runtime_error("the extension can't save its edits");
					std::vector<size_t> changed;
					for (size_t i = 0; i < clips.size(); ++i)
						// A clip that nobody edited yet, on a track with an extension, has no edits stored.
						if (toBase64(each[i]) != clips[i].stored &&
							!(clips[i].stored.empty() && each[i] == input->unedited.at(i)))
							changed.push_back(i);
					Json commands = Json::array();
					for (size_t n = 0; n < changed.size(); ++n)
					{
						Edited& clip = clips[changed[n]];
						const std::string text = toBase64(each[changed[n]]);
						{
							const std::scoped_lock lock(saved->mutex);
							saved->states.at(changed[n]) = text;
						}
						Json settings = Json::parse(clip.stack.back().settings);
						settings["state"] = text;
						clip.stack.back().settings = settings.dump();
						const double span = 0.95 / static_cast<double>(changed.size());
						commands.push_back({{"command", "clip.applyProcessing"},
							{"parameters",
								renderForClip(engine, job, clip.source, std::move(clip.stack), folder,
									{{"clip", clip.id}, {"expectedMedia", clip.media}}, clip.referenced, nullptr,
									&clip.musical, written, span * static_cast<double>(n), span)}});
					}
					if (commands.size() == 1)
						result["clips"].push_back(
							job.command("clip.applyProcessing", commands.front().at("parameters")));
					else if (!commands.empty())
						result["clips"] =
							job.command("history.transaction",
								   {{"description", "Offline processing"}, {"commands", std::move(commands)}})
								.at("results");
					if (!result.at("clips").empty())
						result.update(Json(result.at("clips").front()));
				}
				catch (...)
				{
					removeFiles(written);
					job.command("extension.finishEdit", {{"session", id}});
					throw;
				}
				job.command("extension.finishEdit", {{"session", id}});
				return result;
			});
	}

	void ExtensionEditors::finish(uint64_t session)
	{
		if (const auto found = m_sessions.find(session); found != m_sessions.end())
		{
			found->second->saving = false;
			if (!found->second->again && found->second->closing)
			{
				m_sessions.erase(found);
				updateInstances();
			}
		}
		// The edits that came meanwhile, in this editor or in another one of its clips.
		const std::map<uint64_t, std::shared_ptr<Session>> sessions = m_sessions;
		for (const auto& [id, each] : sessions)
			if (!each->saving && std::exchange(each->again, false))
				saveLast(id);
	}

	void ExtensionEditors::saveLast(uint64_t session)
	{
		const auto found = m_sessions.find(session);
		if (found == m_sessions.end())
			return;
		save(*found->second);
		// Else finish ends it.
		if (!found->second->closing || found->second->saving || found->second->again)
			return;
		m_sessions.erase(found);
		updateInstances();
	}

	void ExtensionEditors::end(uint64_t session, bool discard)
	{
		const auto found = m_sessions.find(session);
		if (found == m_sessions.end())
			return;
		if (!discard)
		{
			found->second->closing = true;
			saveLast(session);
			return;
		}
		m_sessions.erase(found);
		updateInstances();
	}

	void ExtensionEditors::close(ObjectId clip)
	{
		if (const std::shared_ptr<Session> session = sessionOf(clip))
			end(session->slot.id, false);
	}

	void ExtensionEditors::update()
	{
		*m_posted = false; // before what follows: a plugin that reports something meanwhile posts again
		updateInstances(); // a plugin that is ready now, or wants to be activated again
		if (m_instances->takeStateDirty())
			for (const auto& [id, session] : m_sessions)
				save(*session);
	}

	void ExtensionEditors::announceClosed(CommandContext& context)
	{
		for (const plugins::SlotInstances::EditorEvent& event : m_instances->takeEditorEvents())
		{
			const auto clips = m_editorClips.find(event.slot);
			if (event.kind == plugins::SlotInstances::EditorEvent::Kind::Pressed && clips != m_editorClips.end())
				context.emit("extension.editorPressed", {{"clip", clips->second.front()}, {"clips", clips->second}});
			if (event.kind != plugins::SlotInstances::EditorEvent::Kind::Closed)
				continue;
			if (clips != m_editorClips.end())
			{
				context.emit("extension.editorClosed", {{"clip", clips->second.front()}, {"clips", clips->second}});
				m_editorClips.erase(clips);
			}
			// A plugin that failed has no edits to save any more, and the next editor needs another one.
			end(event.slot, m_instances->lost(event.slot));
		}
		if (!m_sessions.empty() && m_format != std::make_pair(m_preview->sampleRate(), m_preview->blockSize()))
			updateInstances();
	}

	void ExtensionEditors::sync(const Project& project, uint64_t opened)
	{
		bool update = false;
		for (auto each = m_sessions.begin(); each != m_sessions.end();)
		{
			Session& session = *each->second;
			std::vector<std::string> states;
			for (const Session::Member& member : session.clips)
			{
				const auto clip = project.clips.find(member.clip);
				const OfflineProcess* extension =
					opened == m_opened && clip != project.clips.end() ? extensionOf(clip->second) : nullptr;
				const Json settings = extension != nullptr ? Json::parse(extension->settings) : Json::object();
				if (settings.value("plugin", std::string()) != session.plugin)
					break;
				states.push_back(settings.at("state").get<std::string>());
			}
			if (states.size() != session.clips.size())
			{
				each = m_sessions.erase(each);
				update = true;
				continue;
			}
			const double start = session.musical.startSeconds;
			follow(session);
			update = update || start != session.musical.startSeconds;
			++each;
			// The clips whose edits an undo or redo changed, rather than the plugin's own edit.
			std::vector<std::optional<std::string>> restored(states.size());
			{
				const std::scoped_lock lock(session.saved->mutex);
				for (size_t i = 0; i < states.size(); ++i)
				{
					Session::Member& member = session.clips[i];
					if (states[i] == member.stored)
						continue;
					member.stored = states[i];
					if (states[i] != session.saved->states[i])
						restored[i] = states[i];
					session.saved->states[i].reset();
				}
			}
			if (std::any_of(restored.begin(), restored.end(), [](const auto& state) { return state.has_value(); }))
				restore(session, std::move(restored));
		}
		if (update)
			updateInstances();
	}

	void ExtensionEditors::restore(Session& session, std::vector<std::optional<std::string>> states)
	{
		// The plugin may not be made yet, and what it saves without edits not known: the job before the restoring one
		// reads that.
		auto state = std::make_shared<std::vector<uint8_t>>();
		static_cast<void>(m_engine.pluginHosts().run(
			[state, input = session.input, states = std::move(states)]
			{
				std::vector<std::vector<uint8_t>> edits(states.size());
				for (size_t i = 0; i < states.size(); ++i)
				{
					const std::optional<std::string>& text = states[i];
					if (text && !text->empty())
						edits[i] = fromBase64(*text).value_or(std::vector<uint8_t>());
					else if (text && i < input->unedited.size())
						edits[i] = input->unedited[i];
				}
				*state = edits.size() == 1 ? std::move(edits.front()) : plugin::packEdits(edits);
			}));
		m_instances->restoreState(session.slot.id, std::move(state));
	}

	// ---- Commands ----

	void registerExtensionCommands(ProjectModel& model, Engine& engine)
	{
		const Json integer = {{"type", "integer"}};
		const Json integers = {{"type", "array"}, {"items", integer}};
		const Json jobResult = objectSchema({{"job", Jobs::schema()}}, {"job"});
		const Json sharedCopies = {{"type", "string"}, {"enum", {"newVersion", "all"}}};
		const Json clipOnly = objectSchema({{"clip", integer}}, {"clip"});
		const Json boolean = {{"type", "boolean"}};
		const Json editorSchema = objectSchema({{"clip", integer}, {"clips", integers}, {"width", integer},
												   {"height", integer}, {"docked", boolean}, {"open", boolean}},
			{"clip", "clips", "width", "height", "docked", "open"});
		const Json size = {{"type", "integer"}, {"minimum", 1}, {"maximum", 100000}};
		const Json place = {{"type", "integer"}, {"minimum", -1000000}, {"maximum", 1000000}};
		const Json areaSchema =
			objectSchema({{"x", place}, {"y", place}, {"width", size}, {"height", size},
							 {"window",
								 {{"type", "integer"}, {"minimum", 0},
									 {"description", "on Linux, the X11 id of the window that the area is in"}}}},
				{"x", "y", "width", "height"});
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
				"musical context that the plug-in sees, else the first event that plays the clip does. events gives "
				"further audio events with the same extension, whose clips the plug-in edits together with that one, "
				"at "
				"their places in the project; an editor that is open with other clips than these closes first. scale "
				"is "
				"the UI scale (the user setting ui.scale by default), on top of the scale of the monitor and the "
				"plug-in's own (plugin.setEditorScale). While the editor is open, the plug-in sees where the transport "
				"is, and "
				"what it plays by itself as the user edits, such as a dragged note, is heard with the auditions. What "
				"the user "
				"edits there is saved with the project and rendered into a new file that the clip plays, each time as "
				"a "
				"job extension.edit and an undo step, for all the clips that the edit changed; undo and redo give the "
				"plugin the edits back that the project "
				"then "
				"has. The job's result is the editor's size, its clip and clips, all it has, and open, false if it "
				"closed before it was open, as when "
				"the extension was removed meanwhile; else extension.editorOpened follows; an editor that is "
				"open "
				"stays, without the event. The editor closes when its window is closed (extension.editorClosed), the "
				"extension or its clip is gone or another project opens. With area, a part of the desktop in its "
				"pixels (on macOS in points from the primary monitor's upper left corner), a new editor has no window "
				"of its own but covers it, as in the project window's lower zone, "
				"and "
				"docked says whether it does, which no editor can while Kuhbeat runs natively on Wayland "
				"(extension.placeEditor). "
				"extension.editorPressed follows each time a mouse button goes down in the editor.",
				objectSchema({{"clip", integer}, {"event", integer}, {"events", integers},
					{"scale", {{"type", "number"}, {"exclusiveMinimum", 0}}}, {"area", areaSchema}}),
				jobResult, false},
			[&model, &engine](CommandContext& context)
			{
				const Clip& clip = clipOf(model.project(), context.parameters());
				require(extensionOf(clip) != nullptr, "the clip has no extension");
				const double scale = context.parameters().value("scale", engine.setting("ui.scale").get<double>());
				require(std::isfinite(scale), "scale must be positive");
				std::vector<ExtensionEditors::Audio> audio = {
					{clip.id, context.parameters().value("event", ObjectId{0})}};
				const Json extension = Json::parse(extensionOf(clip)->settings);
				for (const Json& further : context.parameters().value("events", Json::array()))
				{
					const Json playing = {{"event", further}};
					const Clip& other = clipOf(model.project(), playing);
					const OfflineProcess* const its = extensionOf(other);
					require(its != nullptr && Json::parse(its->settings).at("plugin") == extension.at("plugin"),
						"audio event " + further.dump() + " doesn't have the extension " +
							extension.at("name").get<std::string>());
					if (std::none_of(audio.begin(), audio.end(),
							[&other](const ExtensionEditors::Audio& each) { return each.clip == other.id; }))
						audio.push_back({other.id, further.get<ObjectId>()});
				}
				require(audio.size() <= plugin::g_maxAudioSources,
					"an editor has " + std::to_string(plugin::g_maxAudioSources) + " clips at most");
				// First what happened to the last editor, such as a crash just now.
				model.extensionEditors().announceClosed(context);
				ExtensionEditors::Opening pending =
					model.extensionEditors().open(audio, scale, areaOf(context.parameters()));
				auto opening =
					std::make_shared<std::future<plugins::SlotInstances::EditorResult>>(std::move(pending.result));
				Json clips = Json::array();
				for (const ExtensionEditors::Audio& each : audio)
					clips.push_back(each.clip);
				return engine.startJob("extension.openEditor",
					[opening, id = pending.clip, session = pending.session, clips = std::move(clips)](JobContext& job)
					{
						const plugins::SlotInstances::EditorResult editor = opening->get();
						Json parameters = {{"clip", id}, {"clips", clips}, {"width", editor.width},
							{"height", editor.height}, {"docked", editor.docked}, {"open", true}};
						if (editor.ok && !editor.changed)
							return parameters;
						parameters.erase("open");
						parameters["session"] = session;
						parameters["error"] = editor.ok ? "" : editor.error;
						return job.command("extension.finishOpenEditor", parameters);
					});
			});

		engine.registerCommand(
			{"extension.finishOpenEditor", 1,
				"Internal end of extension.openEditor's job: announces extension.editorOpened, or "
				"with an error ends the "
				"plugin and fails with it, unless the editor was closed meanwhile. Engine-posted work only.",
				objectSchema({{"clip", integer}, {"clips", integers}, {"session", integer}, {"width", integer},
								 {"height", integer}, {"docked", boolean}, {"error", {{"type", "string"}}}},
					{"clip", "clips", "session", "width", "height", "docked", "error"}),
				editorSchema, false},
			[&model](CommandContext& context)
			{
				require(context.internal(), "only a job can end opening an editor");
				Json editor = context.parameters();
				const auto session = editor.at("session").get<uint64_t>();
				const auto error = editor.at("error").get<std::string>();
				// It may have closed meanwhile, and another one opened.
				const bool current = model.extensionEditors().has(session);
				editor.erase("error");
				editor.erase("session");
				if (current && !error.empty())
				{
					const std::string problem = model.extensionEditors().problem(session);
					model.extensionEditors().end(session, true);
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
				"area makes it a window of its own again. clip is any of its clips. An editor that can be resized gets "
				"the area's size. Does "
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
								   "extension.editorClosed follows, with the editor's clips and clip, the first one. "
								   "Does nothing if it isn't open.",
								   clipOnly, clipOnly, false},
			[&model](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				model.extensionEditors().close(parameters.at("clip").get<ObjectId>());
				return parameters;
			});

		engine.registerCommand(
			{"extension.finishEdit", 1, "Internal end of an extension.edit job. Engine-posted work only.",
				objectSchema({{"session", integer}}, {"session"}), {{"type", "object"}}, false},
			[&model](CommandContext& context)
			{
				require(context.internal(), "only a job can end an edit");
				model.extensionEditors().finish(context.parameters().at("session").get<uint64_t>());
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
