// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/engine.h"

#include "engine/audio/audioengine.h"
#include "engine/document/channelformat.h"
#include "engine/document/extensions.h"
#include "engine/document/joystick.h"
#include "engine/document/performancecommands.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/jobs/jobs.h"
#include "engine/media/audiocd.h"
#include "engine/media/backup.h"
#include "engine/media/diskspace.h"
#include "engine/media/medialibrary.h"
#include "engine/media/video.h"
#include "engine/metronome/metronomecommands.h"
#include "engine/metronome/patternlibrary.h"
#include "engine/midi/controllernames.h"
#include "engine/midi/controllersurfaces.h"
#include "engine/midi/devices.h"
#include "engine/midi/drummaps.h"
#include "engine/midi/genericremote.h"
#include "engine/midi/mackiecontrol.h"
#include "engine/midi/remotecontroleditor.h"
#include "engine/peaks/peakcache.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/hostmenu.h"
#include "engine/plugins/pluginmanager.h"
#include "engine/plugins/systemcomponents.h"
#include "engine/processors/builtin.h"
#include "engine/settings/profiles.h"
#include "engine/settings/usersettings.h"
#include "platform/cd/drive.h"
#include "platform/log.h"
#include "platform/rt/realtime.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>

namespace gnubase::engine
{
	namespace detail
	{
		// Where the engine posts a client's messages.
		struct Mailbox
		{
			std::mutex mutex;
			std::condition_variable arrived;
			std::deque<Message> messages;
			std::function<void(const Event&)> listener; // a Listener's mailbox hands events to it instead
			std::string name;                           // the client's, for the command log
			std::function<void()> onArrival;            // called after a message was queued

			void post(Message message)
			{
				{
					// Under the lock, so a Listener that stops waits for a call that runs.
					const std::scoped_lock lock(mutex);
					if (listener)
					{
						if (const auto* event = std::get_if<Event>(&message))
							listener(*event);
						return;
					}
					messages.push_back(std::move(message));
					if (onArrival)
						onArrival(); // under the lock too, so a client that goes away waits for a call that runs
				}
				arrived.notify_all();
			}

			// Removes and returns the first message that matches, waiting up to timeout for one.
			template <typename Match> std::optional<Message> take(std::chrono::milliseconds timeout, Match match)
			{
				std::unique_lock lock(mutex);
				std::optional<Message> found;
				arrived.wait_for(lock, timeout,
					[&]
					{
						const auto it = std::find_if(messages.begin(), messages.end(), match);
						if (it == messages.end())
							return false;
						found = std::move(*it);
						messages.erase(it);
						return true;
					});
				return found;
			}
		};
	}

	namespace
	{
		// How many commands engine.commandLog keeps.
		constexpr size_t g_commandLogSize = 256;
		// How often the engine asks whether an auto save is due (project.autoSave, docs/features/project-files.md).
		constexpr std::chrono::seconds g_autoSaveCheck{30};

		Json toJson(const CommandInfo& info)
		{
			return {{"name", info.name}, {"version", info.version}, {"description", info.description},
				{"parameters", info.parameters}, {"result", info.result}, {"query", info.query},
				{"consumes", info.consumes}, {"writesFiles", info.writesFiles}};
		}

		struct HostingSettings
		{
			plugins::HostingMode mode = plugins::g_defaultHostingMode;
			std::map<std::string, plugins::HostingMode> overrides;
		};

		// The hosting mode and overrides from the user settings (plugins.hostingMode, plugins.hostingOverrides).
		HostingSettings readHostingSettings(const settings::Store& store)
		{
			HostingSettings result;
			const Json& mode = store.value(plugins::g_hostingModeSetting);
			if (mode.is_string())
				if (const auto parsed = plugins::parseHostingMode(mode.get<std::string>()))
					result.mode = *parsed;
			const Json& overrides = store.value(plugins::g_hostingOverridesSetting);
			if (overrides.is_object())
				for (const auto& item : overrides.items())
					if (item.value().is_string())
						if (const auto parsed = plugins::parseHostingMode(item.value().get<std::string>()))
							result.overrides[item.key()] = *parsed;
			return result;
		}
	}

	namespace
	{
		// The ids of the plugins that the project has in slots and as instruments.
		std::set<std::string> pluginsIn(const Project& project)
		{
			std::set<std::string> plugins;
			for (const auto& [id, slot] : project.slots)
				plugins.insert(slot.plugin);
			// A built-in instrument goes by its bare id there.
			for (const auto& [id, channel] : project.channels)
				if (!channel.instrument.empty())
					plugins.insert(channel.instrument.find(':') == std::string::npos ? "builtin:" + channel.instrument
																					 : channel.instrument);
			return plugins;
		}
	}

	const char* version()
	{
		return GNUBASE_VERSION;
	}

	Engine::Engine(std::vector<std::unique_ptr<audio::Backend>> backends,
		const std::filesystem::path& settingsDirectory,
		std::vector<std::unique_ptr<gnubase::midi::Backend>> midiBackends, bool factorySettings, bool deactivated)
		: m_settingsDirectory(settingsDirectory),
		  m_profileDirectory(factorySettings ? std::filesystem::path() : settingsDirectory)
	{
		settings::switchProfile(m_profileDirectory); // before any of the settings are read
		registerCommand({"engine.version", 1, "The GNUbase version.", CommandInfo{}.parameters,
							Json::parse(R"({"type": "object", "properties": {"version": {"type": "string"}},
								"required": ["version"]})"),
							true},
			[](CommandContext&) { return Json{{"version", version()}}; });
		registerCommand({"engine.commands", 1, "Every command with its documentation, parameters and result.",
							CommandInfo{}.parameters,
							Json::parse(R"({"type": "object", "properties": {"commands": {"type": "array"}},
								"required": ["commands"]})"),
							true},
			[this](CommandContext&)
			{
				Json list = Json::array();
				for (const CommandInfo& info : commands())
					list.push_back(toJson(info));
				return Json{{"commands", list}};
			});
		registerCommand(
			{"engine.commandLog", 1,
				"The last 256 commands that ran, oldest first, without queries: what the UI and other "
				"clients did. Each with its request id (events name it too), the client that sent it (ui, "
				"mcp, lua, app for the command line, engine for the engine's own commands), the command, "
				"its parameters, and the error if it failed. Commands the engine ran on its own that changed "
				"nothing, such as tries to open a lost audio device again, are left out, and so are due auto saves "
				"that fail again (project.autoSave).",
				CommandInfo{}.parameters, Json::parse(R"({"type": "object", "properties": {"commands":
								{"type": "array", "items": {"type": "object", "properties": {"request": {"type":
								"integer"}, "client": {"type": "string"}, "command": {"type": "string"}, "parameters":
								{}, "error": {"type": "string"}}, "required": ["request", "client", "command",
								"parameters"]}}}, "required": ["commands"]})"),
				true},
			[this](CommandContext&) { return Json{{"commands", Json(m_commandLog)}}; });
		processors::registerCommands(*this);
		m_plugins = std::make_unique<plugins::HostManager>();
		m_plugins->setDeactivated(deactivated);
		m_plugins->registerCommands(*this);
		m_plugins->onReport([this] { post("pluginhost.check"); });
		m_jobs = std::make_unique<Jobs>(*this);
		m_jobs->registerCommands(*this);
		m_settings = std::make_unique<settings::Store>(settings::userFormat(), m_profileDirectory);
		HostingSettings hosting = readHostingSettings(*m_settings);
		m_plugins->restoreHosting(hosting.mode, std::move(hosting.overrides));
		m_pluginManager = std::make_unique<plugins::PluginManager>(*this, *m_settings, *m_plugins);
		m_pluginManager->registerCommands(*this);
		m_plugins->onRepeatedFailure([this](CommandContext& context, const plugins::PluginFailure& failure)
			{ m_pluginManager->blocklist(context, failure.plugin, failure.path, failure.reason); });
		m_plugins->onPluginLoaded(
			[this](const plugins::PluginRef& ref, const plugin::Descriptor& descriptor)
			{
				if (m_pluginManager->noteLoaded(ref, descriptor))
					broadcast("plugins.changed", {{"added", Json::array({ref.id})}});
			});
		// The first project gets the last used bus configuration, as project.new gives it (#2218).
		m_project = std::make_unique<ProjectModel>(m_settings->value("audio.lastBusConfiguration"));
		m_project->registerCommands(*this, *m_jobs);
		registerSystemComponentCommands(*this, *m_project);
		m_pluginManager->onInProject([this] { return pluginsIn(m_project->project()); });
		m_cdDrives = cd::drives;
		registerAudioCdCommands(*this, *m_jobs, *m_project, m_cdDrives);
		registerMediaLibraryCommands(*this, *m_jobs, *m_project);
		settings::registerCommands(*this, *m_settings,
			[this](CommandContext& context, const std::vector<std::string>& keys) { settingsChanged(context, keys); });
		registerVideoSettingCommands(*this, *m_settings); // video.get, video.set (#198)
		settings::registerProfileCommands(*this, m_profileDirectory);
		m_audio = std::make_unique<AudioEngine>(
			m_project->snapshots(), *m_settings, std::move(backends), std::move(midiBackends));
		m_audio->setExtensionPreview(m_project->extensionEditors().preview());
		m_audio->registerCommands(*this);
		m_project->setQuickControlRemoteInput(
			[this](const std::string& key) { m_audio->setQuickControlRemoteInput(key); });
		m_project->setQuickControlGlobalRemoteInput(
			[this](const std::string& key) { m_audio->setQuickControlGlobalRemoteInput(key); });
		m_project->setMidiOutput([this](const std::string& key, const audio::MidiMessage& message)
			{ return m_audio->playMidiOutput(key, message); });
		midi::registerGenericRemoteCommands(
			*m_project, *this, [this](const std::string& key) { m_audio->setGenericRemoteInput(key); });
		midi::registerMackieControlCommands(
			*m_project, *this, [this](const std::vector<std::string>& keys) { m_audio->setMackieControlInputs(keys); },
			[this](midi::RemoteDisplay display) { m_audio->setRemoteDisplay(display); });
		midi::registerControllerSurfaceCommands(*m_project, *this,
			[this](const std::vector<std::string>& keys) { m_audio->setControllerSurfaceInputs(keys); });
		midi::registerRemoteControlEditorCommands(*m_project, *this);
		registerJoystickCommands(*m_project, *this);
		metronome::registerClickAuditionCommands(*m_project, *this, *m_audio);
		midi::registerDrumMapAuditionCommand(*m_project, *this, *m_audio);
		midi::registerDeviceCommands(*this);
		midi::registerControllerNameCommands(*this);
		m_project->setSlotStatus([this](ObjectId slot) { return m_audio->slotStatus(slot); });
		m_project->setPluginProblems([this] { return m_audio->pluginProblems(); });
		registerPluginPerformanceCommands(*m_project, *this, [this](ObjectId slot) { return m_audio->slotLoad(slot); });
		m_project->setSlotLatency([this](ObjectId slot) { return m_audio->slotLatency(slot); });
		m_project->setSlotParameterText({[this](ObjectId slot, uint32_t parameter, double value)
			{
				plugins::ParameterText text = m_audio->slotParameterValueToText(slot, parameter, value);
				return ProjectModel::SlotParameterText::ValueText{std::move(text.text), text.unanswered};
			},
			[this](ObjectId slot, uint32_t parameter, const std::string& text)
			{
				const plugins::ParameterNumber value = m_audio->slotParameterTextToValue(slot, parameter, text);
				return ProjectModel::SlotParameterText::TextValue{value.value, value.unanswered};
			}});
		m_project->setSlotOutputs([this](ObjectId slot) { return m_audio->slotOutputs(slot); });
		m_project->setSlotSideChainInputs([this](ObjectId slot) { return m_audio->slotSideChainInputs(slot); });
		m_project->setSlotRemoteControls([this](ObjectId slot) { return m_audio->slotRemoteControls(slot); });
		m_project->setSlotKeySwitches(
			[this](ObjectId slot, const std::string& plugin) { return m_audio->slotKeySwitches(slot, plugin); });
		m_project->setSlotNoteExpressions(
			[this](ObjectId slot, const std::string& plugin, uint32_t port, uint32_t channel)
			{ return m_audio->slotNoteExpressions(slot, plugin, port, channel); });
		m_project->setSlotPresets({[this](const std::string& plugin)
			{
				const AudioEngine::PluginPresetList listed = m_audio->pluginPresets(plugin);
				return ProjectModel::SlotPresets::List{listed.presets, listed.pending};
			},
			[this](ObjectId slot, std::function<bool(plugins::PluginSlot&)> action)
			{ return m_audio->loadSlot(slot, std::move(action)); },
			[this](ObjectId slot, plugin::StateContext context, const std::map<uint32_t, double>& own)
			{ return m_audio->saveSlotState(slot, context, own); },
			[this](ObjectId slot) { return m_audio->slotGeneration(slot); },
			[this](ObjectId slot, std::shared_ptr<const std::vector<uint8_t>> state)
			{ m_audio->adoptSlotState(slot, std::move(state)); },
			[this](ObjectId slot, std::shared_ptr<const std::vector<uint8_t>> before)
			{ m_audio->restoreSlotState(slot, std::move(before)); },
			[this](const std::optional<std::vector<ObjectId>>& slots) { return m_audio->saveSlotStates(slots); }});
		m_audio->setPluginStateChanged([this] { m_project->pluginStateChanged(); });
		m_project->setSlotEditors({[this](ObjectId slot, bool floating, double scale, bool allowWindowResize)
			{ return m_audio->openSlotEditor(slot, floating, scale, allowWindowResize); },
			[this](const std::string& plugin, double scale) { m_audio->setSlotEditorScale(plugin, scale); },
			[this](ObjectId slot) { return m_audio->closeSlotEditor(slot); }, [this](ObjectId slot, bool shown)
			{ return m_audio->setSlotEditorShown(slot, shown); }, [this](ObjectId slot, uint32_t width, uint32_t height)
			{ return m_audio->resizeSlotEditor(slot, width, height); },
			[this](ObjectId slot) { return m_audio->slotGeneration(slot); },
			[this](ObjectId slot) { return m_audio->captureSlotEditor(slot); }});
		// The project's previews (reference manual pp. 132-133): rendered through the audio engine, offline or in real
		// time through external hardware, and played from the hub without opening the project.
		m_project->setPreviewRenderer([this](double seconds, std::optional<time::Samples> start)
			{ return m_audio->renderPreview(seconds, start); },
			[this](double seconds, std::optional<time::Samples> start, bool waiting)
			{ return m_audio->previewWork(seconds, start, toJson(m_project->project()), waiting); });
		m_project->setPreviewPlayback(
			{[this](std::vector<float> samples, int channels, double sampleRate, std::string file)
				{ m_audio->playPreview(std::move(samples), channels, sampleRate, std::move(file)); },
				[this] { m_audio->stopPreview(); }, [this] { return m_audio->previewPlaying(); },
				[this] { return m_audio->previewFile(); }});
		m_project->setTransportState([this] { return m_audio->transportState(); },
			[this](const TransportState& state) { m_audio->restoreTransport(state); });
		m_audio->setSlotDescriber(
			[this](ObjectId slot) { return m_project->describeSlot(m_project->project(), slot); });
		m_project->setHostMenuClosed([this](ObjectId slot, uint32_t popup, bool chosen, uint32_t action)
			{ m_audio->slotHostMenuClosed(slot, popup, chosen, action); });
		// The controllers that record-enabled tracks that write automation received from their MIDI input, for
		// automation.writeInput to write onto their automation tracks (reference manual p. 1184).
		m_project->setControllerAutomationInput([this] { return m_audio->takeControllerAutomationInput(); });
		// Parameter changes that a slot's plugin made itself, for the stop or jump that ends a write pass to write
		// before it punches out (#70).
		m_project->setPluginChangesInput([this] { return m_audio->takePluginChanges(); });
		// A stopped or jumping playback punches running automation write passes out (reference manual p. 885).
		m_audio->setTransportHook(
			[this](CommandContext& context, const std::string& command, const Json& before, const Json& status)
			{
				followCycle(status);
				m_project->transportCommandRan(context, command, before, status);
				m_project->announceAutomationValues(context); // what plays at the cursor now (#2874)
			});
		m_audio->setProject([this]() -> const Project& { return m_project->project(); });
		m_audio->setPlaysAutomation([this] { return m_project->playsAutomation(); });
		m_audio->setWaitsForFaderWrites([this] { return m_project->waitsForFaderWrites(); });
		m_project->setFaderWritePosition([this](ObjectId channel, const Json& transport)
			{ return m_audio->faderWritePosition(channel, transport); });
		// Play Selection Solo solos the selection's tracks for playback and restores the solo state afterwards.
		m_audio->setSelectionSolo([this](CommandContext& context, const std::vector<ObjectId>& tracks)
			{ m_project->beginSelectionSolo(tracks, context); },
			[this](CommandContext& context) { m_project->restoreSelectionSolo(context); });
		m_project->setRecords([this] { return m_audio->records(); });
		const auto recordSetup = [this]
		{
			// Into the project's media folder, or for a project without a project folder one of the user's.
			const Project& project = m_project->project();
			RecordSetup setup;
			setup.project = m_project->openedRevision();
			setup.format = recordFormat(project);
			// The preferences' strings (reference manual p. 1615); the recorder cuts them for the bext chunk.
			const FileText text{m_settings->get(settings::g_audioBroadcastDescription),
				m_settings->get(settings::g_audioBroadcastAuthor),
				m_settings->get(settings::g_audioBroadcastReference)};
			if (setup.format.broadcast)
			{
				setup.format.broadcast->description = text.description;
				setup.format.broadcast->originator = text.author;
				setup.format.broadcast->originatorReference = text.reference;
			}
			if (setup.format.text)
				setup.format.text = text;
			if (m_settings->get(settings::g_audioWaveOver4GB) == "split")
				setup.format.rf64 = Rf64::Never;
			setup.folder = m_project->writeFolder();
			// With the chord track record-enabled, MIDI and instrument tracks that only monitor play in chord events
			// too (reference manual p. 1345).
			const bool chords = project.chords.recordEnable &&
				std::any_of(project.trackById.begin(), project.trackById.end(),
					[](const auto& entry) { return entry.second.type == TrackType::Chord; });
			for (const ObjectId id : project.trackOrder())
			{
				const Track& track = project.trackById.at(id);
				const auto channel = project.channels.find(track.channel);
				if (!track.enabled || channel == project.channels.end())
					continue;
				const bool notes = track.type == TrackType::Midi || track.type == TrackType::Instrument;
				if (notes && channel->second.noteExpression.latchBuffer)
					setup.latchBuffers.insert(track.channel);
				const bool locked = channel->second.armed() && track.lock; // nothing is added to it (#2929)
				if (locked)
					setup.locked.push_back(track.name);
				if (!channel->second.armed() || locked)
				{
					if (notes && chords && (locked || channel->second.monitor))
						setup.midiTracks.push_back({id, track.channel, true, {}, false});
					continue;
				}
				if (track.type == TrackType::Audio && channel->second.input != 0)
				{
					setup.tracks.push_back({id, track.name, {}, m_project->recordFolder(track)});
				}
				else if (notes)
				{
					MidiRecordTrack midi{id, track.channel, false, {}, channel->second.noteExpression.overdub};
					// While the track writes automation too, controllers whose record destination on conflict is an
					// automation track go there instead of the part (reference manual p. 1184).
					if (track.writeAutomation && project.automationSettings.suspendWrite.count("others") == 0)
						for (size_t controller = 0; controller < 128; ++controller)
							if (project.ccAutomation.recordDestination(static_cast<uint8_t>(controller)) ==
								CcRecordDestination::AutomationTrack)
								midi.controllersToAutomation.set(controller);
					const auto edited = std::find_if(project.recordParts.begin(), project.recordParts.end(),
						[&project, id](ObjectId part)
						{
							const auto found = project.midiParts.find(part);
							return found != project.midiParts.end() && found->second.track == id;
						});
					midi.part = edited != project.recordParts.end() ? *edited : 0;
					setup.midiTracks.push_back(midi);
				}
			}
			return setup;
		};
		m_audio->setRecordSetup(recordSetup);
		registerCommand(
			{"noteExpression.resetLatchBuffer", 1,
				"Reset Latch Buffer (reference manual p. 1308): empties the latch buffer of a MIDI or instrument "
				"track (noteExpression.set latchBuffer), so that the notes that start from now on get no value from "
				"it until the track receives an assigned message again. Changes nothing in the project. Refuses a "
				"track that is no MIDI or instrument track.",
				Json::parse(R"({"type": "object", "additionalProperties": false, "required": ["track"],
					"properties": {"track": {"type": "integer"}}})"),
				Json::object(), false},
			[this](CommandContext& context)
			{
				const Project& project = m_project->project();
				const auto id = context.parameters().at("track").get<ObjectId>();
				const auto track = project.trackById.find(id);
				if (track == project.trackById.end() ||
					(track->second.type != TrackType::Midi && track->second.type != TrackType::Instrument))
					throw CommandError("no MIDI or instrument track " + std::to_string(id));
				m_audio->resetLatchBuffer(track->second.channel);
				return Json::object();
			});
		registerCommand(
			{"recording.remainingTime", 1,
				"The remaining record time (reference manual p. 356): how many seconds the record-enabled "
				"audio tracks can record before the first disk with one of their record folders is full, at the "
				"project's "
				"sample rate and record bit depth; null while no track would record. With the space "
				"available there in bytes, the channels that would record on any disk and the record folder on that "
				"one: a track's own (track.set recordFolder) if its disk can be read, or the "
				"project's media folder Audio, or for a project without a project folder one of the user's. The disk "
				"is measured off the command thread: each question starts a measurement unless one runs and "
				"answers with the folder's last one at once; only while the folder has none yet does it "
				"wait up to a quarter of a second for it, and both are null while there is none.",
				CommandInfo{}.parameters,
				Json::parse(R"({"type": "object", "properties": {"seconds": {"type": ["number", "null"]},
								"availableBytes": {"type": ["integer", "null"]}, "channels": {"type": "integer"},
								"folder": {"type": "string"}},
								"required": ["seconds", "availableBytes", "channels", "folder"]})"),
				true},
			[this, recordSetup, disks = std::make_shared<std::map<std::filesystem::path, DiskSpace>>()](CommandContext&)
			{
				const RecordSetup setup = recordSetup();
				const Project& project = m_project->project();
				int channels = 0;
				std::map<std::filesystem::path, int> folders; // the channels recorded into each
				for (const RecordTrack& track : setup.tracks)
				{
					const int count =
						channelCount(project.channels.at(project.trackById.at(track.track).channel).format);
					channels += count;
					folders[track.folder.empty() ? setup.folder : track.folder] += count;
				}
				for (auto disk = disks->begin(); disk != disks->end();)
					disk = disk->first == setup.folder || folders.count(disk->first) != 0 ? std::next(disk)
																						  : disks->erase(disk);
				// A slow or unreachable folder, such as one on a network drive, doesn't hold up the commands (#645).
				const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
				const std::optional<DiskUse> first = firstFull(folders, setup.folder,
					[&](const std::filesystem::path& folder)
					{
						const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
							until - std::chrono::steady_clock::now());
						return (*disks)[folder].measure(folder, std::max(left, std::chrono::milliseconds(0)));
					});
				if (!first)
					return Json{{"seconds", nullptr}, {"availableBytes", nullptr}, {"channels", channels},
						{"folder", setup.folder.u8string()}};
				Json seconds = nullptr;
				if (channels > 0)
					seconds = static_cast<double>(first->disk.available) /
						(setup.format.sampleRate * (bitsOf(setup.format.sampleFormat) / 8.0) * first->channels);
				return Json{{"seconds", seconds}, {"availableBytes", first->disk.available}, {"channels", channels},
					{"folder", first->folder.u8string()}};
			});
		registerCommand(
			{"recording.get", 1,
				"The recording in progress: empty tracks while none records. Each armed track that records lists its "
				"files so far with the temporary media id media.peaks answers under while the file grows (media), "
				"path, "
				"channels, sampleRate and takes (position in project samples, offset and length in the file's frames, "
				"continues when a take goes on in the next file). Each MIDI and instrument track that records a part "
				"lists its takes (position and length in project samples) and what they hold so far, as recording.add "
				"takes "
				"it: notes, those still held with held true and the length they have now, and controllers, but a sysEx "
				"without its data, here and in recording.changed: recording.added's part has it; recording "
				"is whether its last take goes on. The engine announces recording.changed as the takes grow, as MIDI "
				"comes in and on new takes; there a MIDI take that goes on, and its held notes, end at the last input: "
				"they go on to where the transport plays. recording.added or recording.failed ends them, or "
				"recording.changed without tracks if a MIDI recording recorded nothing or Re-Record threw the "
				"recording away. If the disk didn't keep up and input was lost, recording.inputLost follows once the "
				"recording has ended: frames of audio input, their length in seconds, and midiEvents, the MIDI input "
				"events of all MIDI and instrument tracks, also of those that only monitor.",
				CommandInfo{}.parameters,
				Json::parse(R"({"type": "object", "properties": {"tracks": {"type": "array", "items": {
					"type": "object", "properties": {
						"track": {"type": "integer"},
						"files": {"type": "array", "items": {
							"type": "object", "properties": {
								"media": {"type": "integer"}, "path": {"type": "string"},
								"channels": {"type": "integer"}, "sampleRate": {"type": "number"},
								"takes": {"type": "array", "items": {
									"type": "object", "properties": {
										"position": {"type": "integer"}, "offset": {"type": "integer"},
										"length": {"type": "integer"}, "continues": {"type": "boolean"}},
									"required": ["position", "offset", "length"]}}},
							"required": ["media", "path", "channels", "sampleRate", "takes"]}},
						"recording": {"type": "boolean"},
						"takes": {"type": "array", "items": {
							"type": "object", "properties": {
								"position": {"type": "integer"}, "length": {"type": "integer"}},
							"required": ["position", "length"]}},
						"notes": {"type": "array", "items": {"type": "object"}},
						"controllers": {"type": "array", "items": {"type": "object"}}},
					"required": ["track"]}}},
					"required": ["tracks"]})"),
				true},
			[this](CommandContext&) { return m_audio->recordingState(); });
		m_peaks = std::make_unique<peaks::PeakCache>(
			[this](const std::string& name, const Json& data) { broadcast(name, data); });
		m_peaks->registerCommands(*this);
		m_audio->setPeakCache(m_peaks.get());
		m_pluginManager->onFound([this] { m_audio->pluginsFound(); });
		applySettings();
		applyAutomationSettings(true, true);
		if (!deactivated && !m_settings->file().empty())
			m_pluginManager->startStartupScan();
		// The first project gets the user's defaults too, as project.new gives them (#2119): the start screen's Close,
		// headless runs and MCP clients stay in it. Queued first, it runs before any client's command.
		const Json& busPresets = m_settings->value("audio.busPresets");
		const auto hasDefault = [&busPresets](const char* direction)
		{ return busPresets.value(direction, Json::object()).contains("Default"); };
		if (!m_settings->value("editing.defaultColors").empty() || hasDefault("input") || hasDefault("output") ||
			m_settings->value("editing.defaultCcAutomation") != toJson(CcAutomationSettings{}) ||
			metronome::hasPatternDefaults(m_settingsDirectory))
			post("project.new");
		m_thread = std::thread([this] { run(); });
		// If the destructor stops the engine meanwhile, the request is queued anyway: harmless, since the command
		// thread fails the requests it didn't run when it stops.
		m_clock.start(g_autoSaveCheck, [this] { post("project.autoSave", {{"due", true}}); });
	}

	Jobs::Work Engine::prepareMixdown(const Json& parameters, const Project* project)
	{
		return m_audio->mixdownWork(parameters, toJson(project != nullptr ? *project : m_project->project()), project);
	}

	Json Engine::startJob(std::string kind, Jobs::Work work)
	{
		return {{"job", m_jobs->start(std::move(kind), std::move(work))}};
	}

	bool Engine::jobCancelled(JobId job) const
	{
		return m_jobs->cancelled(job);
	}

	Engine::~Engine()
	{
		{
			const std::scoped_lock lock(m_mutex);
			GNUBASE_ASSERT(m_clients.empty());
			m_stopping = true;
		}
		m_wake.notify_all();
		m_clock.stop();
		m_thread.join(); // fails the commands that didn't run, which jobs may wait for
		m_jobs.reset();  // no command starts a job anymore; cancels the running ones and waits for them
		m_audio.reset(); // stops the recorder before the peak cache its recordings append to goes
		m_peaks.reset(); // stops its worker while the clients can still be reached
	}

	void Engine::applySettings(CommandContext* context)
	{
		m_project->setMaxUndoSteps(static_cast<size_t>(m_settings->get(settings::g_editingMaxUndoSteps)), context);
		m_project->setScales(m_settings->value("midi.scales"), context);
		MidiChase chase;
		chase.notes = m_settings->get(settings::g_midiChaseNotes);
		chase.controllers = m_settings->get(settings::g_midiChaseControllers);
		chase.programs = m_settings->get(settings::g_midiChasePrograms);
		chase.pitchBend = m_settings->get(settings::g_midiChasePitchBend);
		chase.beyondParts = m_settings->get(settings::g_midiChaseBeyondParts);
		chase.neverReset = m_settings->get(settings::g_midiNeverResetChasedControllers);
		m_audio->setChase(chase);
		m_audio->setMidiResetOnStop(m_settings->get(settings::g_midiResetOnStop));
		m_audio->setStopAfterPunchOut(m_settings->get(settings::g_audioStopAfterPunchOut));
		m_audio->syncSetup().apply(m_settings->value("sync.setup"), context);
		m_audio->syncSettingsChanged();
		m_audio->link().apply(m_settings->get(settings::g_linkEnabled), m_settings->get(settings::g_linkStartStopSync));
		m_audio->headTracking().apply(context);
		m_audio->applyTransportModes();
		m_audio->setMeterResetOnStart(m_settings->get(settings::g_meterResetOnStart));
		m_audio->setMeterLoudness(
			m_settings->get(settings::g_meterMeasureLoudness), m_settings->get(settings::g_meterHoldOnStop));
		m_audio->setMeterRms(static_cast<int>(m_settings->get(settings::g_meterRmsResolution)),
			m_settings->get(settings::g_meterRmsAes17));
		HostingSettings hosting = readHostingSettings(*m_settings);
		if (hosting.mode != m_plugins->mode() || hosting.overrides != m_plugins->overrides())
			m_plugins->setHosting(hosting.mode, std::move(hosting.overrides));
	}

	void Engine::applyAutomationSettings(bool followsEvents, bool writeMode, CommandContext* context)
	{
		std::optional<bool> follows;
		if (followsEvents)
			follows = m_settings->get(settings::g_editingAutomationFollowsEvents);
		std::optional<AutomationWriteMode> mode;
		if (writeMode)
			mode = automationWriteModeFromName(m_settings->get(settings::g_editingAutomationWriteMode));
		m_project->setAutomationUserSettings(follows, mode, context);
	}

	void Engine::settingsChanged(CommandContext& context, const std::vector<std::string>& keys)
	{
		applySettings(&context);
		const auto changed = [&keys](std::string_view key)
		{ return std::find(keys.begin(), keys.end(), key) != keys.end(); };
		// Each only when it changed: what automation.set couldn't save stays until GNUbase ends.
		applyAutomationSettings(changed(settings::g_editingAutomationFollowsEvents.name),
			changed(settings::g_editingAutomationWriteMode.name), &context);
		m_audio->portSettingsChanged(
			context, changed("audio.portSettings"), changed("midi.portSettings"), changed("midi.windowsMidiServices"));
	}

	const Json& Engine::setting(std::string_view key) const
	{
		return m_settings->value(key);
	}

	Json Engine::modifySetting(
		CommandContext& context, std::string_view key, const std::function<Json(const Json& value)>& change)
	{
		rt::assertNotRealtime("engine::Engine::modifySetting");
		const Json before = m_settings->value(key);
		Json value = m_settings->modify(key, change);
		if (value != before)
		{
			context.emit("settings.changed", {{"values", {{std::string(key), value}}}});
			settingsChanged(context, {std::string(key)});
		}
		return value;
	}

	void Engine::setSettings(CommandContext& context, const Json& values)
	{
		rt::assertNotRealtime("engine::Engine::setSettings");
		const std::vector<std::string> keys = m_settings->set(values);
		if (keys.empty())
			return;
		Json changed = Json::object();
		for (const std::string& key : keys)
			changed[key] = m_settings->value(key);
		context.emit("settings.changed", {{"values", std::move(changed)}});
		settingsChanged(context, keys);
	}

	void Engine::registerCommand(CommandInfo info, CommandHandler handler)
	{
		rt::assertNotRealtime("engine::Engine::registerCommand");
		const std::scoped_lock lock(m_mutex);
		const std::string name = info.name;
		auto command = std::make_shared<const Command>(Command{std::move(info), std::move(handler)});
		if (!m_commands.emplace(name, std::move(command)).second)
			throw std::logic_error("command " + name + " is already registered");
	}

	void Engine::post(std::string command, Json parameters)
	{
		rt::assertNotRealtime("engine::Engine::post");
		{
			const std::scoped_lock lock(m_mutex);
			m_requests.push_back({m_nextRequest++, std::move(command), std::move(parameters), nullptr, nullptr});
		}
		m_wake.notify_one();
	}

	void Engine::post(std::string command, Json parameters, std::function<void(Result result)> done)
	{
		rt::assertNotRealtime("engine::Engine::post");
		RequestId id = 0;
		{
			const std::scoped_lock lock(m_mutex);
			id = m_nextRequest++;
			if (!m_stopping)
			{
				m_requests.push_back({id, std::move(command), std::move(parameters), nullptr, std::move(done)});
				m_wake.notify_one();
				return;
			}
		}
		done({id, nullptr, "the engine stopped before " + command + " ran"});
	}

	bool Engine::waits(const std::string& command) const
	{
		rt::assertNotRealtime("engine::Engine::waits");
		const std::scoped_lock lock(m_mutex);
		return std::any_of(m_requests.begin(), m_requests.end(),
			[&command](const Request& request) { return request.command == command; });
	}

	void Engine::broadcast(std::string name, Json data)
	{
		rt::assertNotRealtime("engine::Engine::broadcast");
		std::vector<std::shared_ptr<detail::Mailbox>> clients;
		{
			const std::scoped_lock lock(m_mutex);
			clients = m_clients;
		}
		const Event event{std::move(name), std::move(data), 0};
		for (const auto& client : clients)
			client->post(event);
	}

	rt::SnapshotPublisher<RenderSnapshot>& Engine::renderSnapshots()
	{
		return m_project->snapshots();
	}

	plugins::HostManager& Engine::pluginHosts()
	{
		return *m_plugins;
	}

	plugins::PluginManager& Engine::pluginManager()
	{
		return *m_pluginManager;
	}

	int64_t Engine::playbackPosition() const
	{
		return m_audio->position();
	}

	bool Engine::transportRunning() const
	{
		return m_audio->transportRunning();
	}

	void Engine::setSampleReader(std::function<std::shared_ptr<const processors::Sample>(const std::string& path)> read)
	{
		m_audio->setSampleReader(std::move(read));
	}

	void Engine::setWarpStretcher(std::function<std::shared_ptr<const processors::Sample>(
			const processors::Sample& source, const processors::WarpStyle& style)>
			stretch)
	{
		m_audio->setWarpStretcher(std::move(stretch));
	}

	void Engine::setRenderPluginFactory(plugins::SlotInstances::Factory factory)
	{
		m_audio->setRenderPluginFactory(std::move(factory));
	}

	void Engine::setLinkFactory(LinkFactory factory)
	{
		m_audio->link().setFactory(std::move(factory));
	}

	void Engine::setOfflineSampleWait(std::chrono::milliseconds wait)
	{
		m_audio->setOfflineSampleWait(wait);
	}

	void Engine::setOfflineStreamWait(std::chrono::milliseconds wait)
	{
		m_audio->setOfflineStreamWait(wait);
	}

	void Engine::setOpenFile(std::function<std::unique_ptr<AudioFileReader>(const std::string& path)> open)
	{
		m_audio->setOpenFile(std::move(open));
	}

	void Engine::setJobProgressHook(std::function<void(uint64_t job, const std::string& kind)> hook)
	{
		m_jobs->setProgressHook(std::move(hook));
	}

	void Engine::renderAcrossNextGraph(uint64_t frames)
	{
		m_audio->renderAcrossNextGraph(frames);
	}

	uint64_t Engine::graphBuilds() const
	{
		return m_audio->graphBuilds();
	}

	void Engine::waitForPrefetch(bool wait)
	{
		m_audio->waitForPrefetch(wait);
	}

	void Engine::setCueStartHook(std::function<void()> hook)
	{
		m_audio->setCueStartHook(std::move(hook));
	}

	void Engine::setLocateCuedHook(std::function<void()> hook)
	{
		m_audio->setLocateCuedHook(std::move(hook));
	}

	void Engine::setCommandRanHook(std::function<void(const std::string& command)> hook)
	{
		const std::scoped_lock lock(m_mutex);
		m_commandRanHook = std::move(hook);
	}

	void Engine::readMeters(MeterFrame& frame)
	{
		m_audio->readMeters(frame);
	}

	std::vector<CommandInfo> Engine::commands() const
	{
		const std::scoped_lock lock(m_mutex);
		std::vector<CommandInfo> list;
		list.reserve(m_commands.size());
		for (const auto& entry : m_commands)
			list.push_back(entry.second->info);
		return list;
	}

	void Engine::run()
	{
		for (;;)
		{
			Request request;
			std::deque<Request> left;
			bool stopping = false;
			{
				std::unique_lock lock(m_mutex);
				m_wake.wait(lock, [this] { return m_stopping || !m_requests.empty(); });
				stopping = m_stopping;
				if (stopping)
				{
					left.swap(m_requests); // from here on, post fails at once
				}
				else
				{
					request = std::move(m_requests.front());
					m_requests.pop_front();
				}
			}
			if (stopping)
			{
				// Jobs may wait for commands they posted; they get an error.
				for (const Request& waiting : left)
					if (waiting.done)
						waiting.done({waiting.id, nullptr, "the engine stopped before " + waiting.command + " ran"});
				return;
			}
			execute(request);
		}
	}

	std::shared_ptr<const Engine::Command> Engine::find(const std::string& name) const
	{
		const std::scoped_lock lock(m_mutex);
		const auto found = m_commands.find(name);
		if (found == m_commands.end())
			throw CommandError("unknown command " + name);
		return found->second;
	}

	Json Engine::runInside(const std::string& command, const Json& parameters, CommandContext& outer)
	{
		try
		{
			const std::shared_ptr<const Command> inner = find(command);
			if (const std::string problem = validate(parameters, inner->info.parameters); !problem.empty())
				throw CommandError(problem);
			CommandContext context(parameters, &outer);
			Json value = inner->handler(context);
			if (const std::string problem = validate(value, inner->info.result, "result"); !problem.empty())
				throw CommandError("returned an invalid result: " + problem);
			return value;
		}
		catch (const std::exception& error)
		{
			throw CommandError(command + ": " + error.what());
		}
	}

	void CommandContext::discardEvents(const std::string& name)
	{
		if (m_outer != nullptr)
			m_outer->discardEvents(name);
		else
			m_events.erase(std::remove_if(m_events.begin(), m_events.end(),
							   [&name](const Event& event) { return event.name == name; }),
				m_events.end());
	}

	std::vector<std::string> CommandContext::eventNames() const
	{
		std::vector<std::string> names;
		if (m_outer != nullptr)
			return names;
		for (const Event& event : m_events)
			if (std::find(names.begin(), names.end(), event.name) == names.end())
				names.push_back(event.name);
		return names;
	}

	Json CommandContext::call(const std::string& command, const Json& parameters)
	{
		if (m_outer != nullptr)
			return m_outer->call(command, parameters);
		GNUBASE_ASSERT(m_engine != nullptr);
		if (m_engine == nullptr)
			throw CommandError("no engine runs this command");
		return m_engine->runInside(command, parameters, *this);
	}

	void Engine::followCycle(const Json& transport)
	{
		const auto left = transport.at("left").get<time::Samples>();
		const auto right = transport.at("right").get<time::Samples>();
		m_project->setCycle(transport.at("cycle").get<bool>() && left < right
				? std::make_optional(std::make_pair(left, right))
				: std::nullopt);
	}

	void Engine::execute(Request& request)
	{
		CommandContext context(request.parameters);
		context.m_engine = this;
		context.m_internal = request.sender == nullptr;
		Result result;
		result.request = request.id;
		std::vector<std::shared_ptr<detail::Mailbox>> clients;
		bool query = false;
		try
		{
			const std::shared_ptr<const Command> command = find(request.command);
			query = command->info.query;
			if (const std::string problem = validate(request.parameters, command->info.parameters); !problem.empty())
				throw CommandError(problem);
			Json value = command->handler(context);
			m_audio->sync(); // a changed project gets a new processing graph
			if (m_hostMenuRevision != m_project->revision())
			{
				m_hostMenuRevision = m_project->revision();
				m_audio->setSlotHostMenuData(
					std::make_shared<plugins::hostmenu::Snapshot>(plugins::hostmenu::snapshot(m_project->project())));
			}
			if (Json transport = m_audio->takeTransportMove(); !transport.is_null())
			{
				followCycle(transport); // another project's cycle, or the same one at another tempo or sample rate
				m_audio->sync();        // a loop that plays has a new render snapshot then
				context.emit("transport.changed", std::move(transport));
			}
			for (const plugins::SlotInstances::EditorEvent& event : m_audio->takeSlotEditorEvents())
			{
				switch (event.kind)
				{
				case plugins::SlotInstances::EditorEvent::Kind::Resized:
					context.emit("plugin.editorResized",
						{{"slot", event.slot}, {"width", event.width}, {"height", event.height}});
					break;
				case plugins::SlotInstances::EditorEvent::Kind::Shown:
					context.emit("plugin.editorShown", {{"slot", event.slot}});
					break;
				case plugins::SlotInstances::EditorEvent::Kind::Hidden:
					context.emit("plugin.editorHidden", {{"slot", event.slot}});
					break;
				case plugins::SlotInstances::EditorEvent::Kind::Closed:
					context.emit("plugin.editorClosed", {{"slot", event.slot}});
					break;
				case plugins::SlotInstances::EditorEvent::Kind::Key:
					context.emit("plugin.editorKey",
						{{"slot", event.slot}, {"scancode", event.scancode}, {"character", event.character},
							{"modifiers", event.modifiers}, {"down", event.down}, {"repeat", event.repeat}});
					break;
				case plugins::SlotInstances::EditorEvent::Kind::Frame:
					context.emit("plugin.editorFrame",
						{{"slot", event.slot}, {"x", event.x}, {"y", event.y}, {"width", event.width},
							{"height", event.height}});
					break;
				case plugins::SlotInstances::EditorEvent::Kind::Pressed:
					context.emit("plugin.editorPressed", {{"slot", event.slot}});
					break;
				}
			}
			for (const plugins::SlotInstances::HostMenuEvent& event : m_audio->takeSlotHostMenuEvents())
			{
				if (event.open)
				{
					const Json parameter = event.data.value("parameter", Json());
					const bool hasParameter = parameter.is_number_unsigned();
					m_project->noteHostMenuOpened(event.slot, event.popup, hasParameter,
						hasParameter ? parameter.get<uint32_t>() : plugin::g_noParam, event.pluginActions,
						event.pluginPopup);
					context.emit("plugin.hostMenu", event.data);
				}
				else
				{
					m_project->noteHostMenuClosed(event.slot, event.popup);
					Json data = event.data;
					if (!data.contains("chosen"))
					{
						data["chosen"] = false;
						data["action"] = 0;
					}
					context.emit("plugin.hostMenuClosed", std::move(data));
				}
			}
			m_project->extensionEditors().announceClosed(context);
			if (const std::string problem = validate(value, command->info.result, "result"); !problem.empty())
				throw CommandError(request.command + " returned an invalid result: " + problem);
			// What a control shows changes with an event, so a command without one has no feedback to send.
			if (!context.m_events.empty())
				sendRemoteFeedback(context);
			result.value = std::move(value);
			if (!query)
				m_project->announceTitle(context);
		}
		catch (const std::exception& error)
		{
			result.error = error.what();
			context.m_events.clear(); // a failed command changes nothing
			for (const auto& cleanup : context.m_failureCleanup)
				cleanup();
		}
		if (!query && !context.m_unlogged && (result.ok() || !context.m_quietFailure))
		{
			Json entry = {{"request", request.id}, {"client", request.sender ? request.sender->name : "engine"},
				{"command", request.command}, {"parameters", request.parameters}};
			if (!result.ok())
				entry["error"] = result.error;
			m_commandLog.push_back(std::move(entry));
			if (m_commandLog.size() > g_commandLogSize)
				m_commandLog.pop_front();
		}

		std::function<void(const std::string& command)> ran;
		{
			const std::scoped_lock lock(m_mutex);
			clients = m_clients;
			ran = m_commandRanHook; // a copy, which stays valid while it runs
		}
		if (ran)
			ran(request.command);
		for (Event& event : context.m_events)
		{
			event.request = request.id;
			for (const auto& client : clients)
				client->post(event);
		}
		// After the command's own events, so media.added reaches clients before the peak worker's media.peaksReady.
		try
		{
			m_peaks->sync(m_project->snapshots().latest().media);
		}
		catch (const std::exception& error)
		{
			logging::error("The peaks of the media files are not updated: {}", error.what());
		}
		if (request.sender)
			request.sender->post(std::move(result));
		else if (request.done)
			request.done(std::move(result));
		else if (!result.ok() && !context.m_quietFailure)
			logging::error("{} failed: {}", request.command, result.error);
	}

	void Engine::sendRemoteFeedback(CommandContext& context)
	{
		try
		{
			m_project->sendRemoteFeedback(context);
		}
		catch (const std::exception& error)
		{
			// The command did what it should, whatever its remote control shows.
			logging::error("The remote controls got no feedback: {}", error.what());
		}
	}

	Client::Client(Engine& engine, std::string name, std::function<void()> arrived)
		: m_engine(engine), m_mailbox(std::make_shared<detail::Mailbox>())
	{
		m_mailbox->name = std::move(name);
		m_mailbox->onArrival = std::move(arrived);
		const std::scoped_lock lock(m_engine.m_mutex);
		m_engine.m_clients.push_back(m_mailbox);
	}

	Client::~Client()
	{
		{
			const std::scoped_lock lock(m_engine.m_mutex);
			auto& clients = m_engine.m_clients;
			clients.erase(std::remove(clients.begin(), clients.end(), m_mailbox), clients.end());
		}
		// The command thread may still hold the mailbox; from here on it calls nobody.
		const std::scoped_lock lock(m_mailbox->mutex);
		m_mailbox->onArrival = nullptr;
	}

	Listener::Listener(Engine& engine, std::function<void(const Event&)> function)
		: m_engine(engine), m_mailbox(std::make_shared<detail::Mailbox>())
	{
		m_mailbox->listener = std::move(function);
		const std::scoped_lock lock(m_engine.m_mutex);
		m_engine.m_clients.push_back(m_mailbox);
	}

	Listener::~Listener()
	{
		{
			const std::scoped_lock lock(m_engine.m_mutex);
			auto& clients = m_engine.m_clients;
			clients.erase(std::remove(clients.begin(), clients.end(), m_mailbox), clients.end());
		}
		// The command thread may still hold the mailbox; from here on it only queues what nobody reads.
		const std::scoped_lock lock(m_mailbox->mutex);
		m_mailbox->listener = nullptr;
	}

	RequestId Client::send(std::string command, Json parameters)
	{
		rt::assertNotRealtime("engine::Client::send");
		RequestId id = 0;
		{
			const std::scoped_lock lock(m_engine.m_mutex);
			id = m_engine.m_nextRequest++;
			m_engine.m_requests.push_back({id, std::move(command), std::move(parameters), m_mailbox, nullptr});
		}
		m_engine.m_wake.notify_one();
		return id;
	}

	std::optional<Message> Client::poll()
	{
		return wait(std::chrono::milliseconds(0));
	}

	std::optional<Message> Client::wait(std::chrono::milliseconds timeout)
	{
		rt::assertNotRealtime("engine::Client::wait");
		return m_mailbox->take(timeout, [](const Message&) { return true; });
	}

	Result Client::call(std::string command, Json parameters, std::chrono::milliseconds timeout)
	{
		const std::string name = command;
		const RequestId id = send(std::move(command), std::move(parameters));
		std::optional<Message> message = m_mailbox->take(timeout,
			[id](const Message& candidate)
			{
				const auto* result = std::get_if<Result>(&candidate);
				return result != nullptr && result->request == id;
			});
		if (!message)
			return {id, nullptr, name + " got no result within " + std::to_string(timeout.count()) + " ms"};
		return std::get<Result>(std::move(*message));
	}
}
