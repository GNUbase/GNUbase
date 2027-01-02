// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/audioengine.h"

#include "engine/audio/hrtf.h"
#include "engine/document/latencycommands.h"
#include "engine/document/rendersnapshot.h"
#include "engine/document/serialize.h"
#include "engine/document/stripparameters.h"
#include "engine/engine.h"
#include "engine/midi/devices.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginmanager.h"
#include "engine/plugins/slotinstances.h"
#include "engine/processors/builtin.h"
#include "engine/processors/builtinplugin.h"
#include "engine/processors/drummachine.h"
#include "engine/processors/sampler.h"
#include "engine/settings/usersettings.h"
#include "platform/hosttime.h"
#include "platform/log.h"
#include "platform/rt/realtime.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <iterator>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>

namespace gnubase::engine
{
	namespace
	{
		constexpr double g_maxCaptureSeconds = 600.0;
		constexpr double g_cueSeconds = 2.0; // how far ahead the cue thread positions disk streams
		constexpr auto g_cueInterval = std::chrono::milliseconds(5);
		constexpr auto g_activityInterval = std::chrono::milliseconds(100); // between two midi.activity runs
		constexpr auto g_valuesInterval = std::chrono::milliseconds(40);    // between two automation.syncValues runs
		// The gesture sessions of plugins' own changes that get a command each, and so an undo step, when they waited
		// together (takePluginChanges).
		constexpr size_t g_waitingSessions = 8;
		// The longest pre-roll and post-roll: an hour at 768 kHz.
		constexpr time::Samples g_maxRollAmount = time::Samples{3600} * 768000; // in transport.set's schema too
		constexpr auto g_startWait = std::chrono::seconds(2); // for the streams before playback starts or locates
		constexpr const char* g_gaveUpReading = "the render gave up waiting for audio files to be read: ";
		constexpr auto g_offlineWait = std::chrono::seconds(30); // for the recorder before an offline block
		constexpr auto g_finishWait = std::chrono::seconds(10);  // recording.finish, for the takes
		// For the streams where external sync will start or move playback, before the follower lets it go there
		// (#2318): the cue thread waits for them after cueing a published chase.
		constexpr auto g_followCueWait = std::chrono::milliseconds(500);
		// Rounds of the offline wait for the samplers' samples (10 minutes of 30 s) before a render gives up (#1343).
		constexpr int g_offlineSampleRounds = 20;

		// A cue at a time of the external timecode (#2318): while arranger mode plays a chain, a time along the chain,
		// so the cue goes to the step, repeat and position where the follower will move playback (#1393).
		void placeAtTimecode(Playback::Cue& cue, time::Samples timecode)
		{
			cue.position = timecode;
			cue.enter = timecode;
			if (cue.arranger == nullptr || !cue.arranger->plays())
				return;
			const ArrangerPlace place = arrangerAtChainTime(*cue.arranger, timecode);
			ArrangerState state;
			state.step = place.step;
			state.repeat = place.repeat;
			cue.arrangerState = arrangerIdentity(*cue.arranger, state);
			cue.position = place.position;
			cue.enter = place.position;
		}
		constexpr size_t g_offlineMidi = 1024;                 // MIDI messages per block another device renders
		constexpr int64_t g_maxCaptureRead = int64_t{1} << 20; // frames one audio.capture returns at most
		constexpr int64_t g_maxThreads = 64;
		constexpr int64_t g_maxLatency = 65536; // frames: the dummy device's latencies and the record shift
		// Frames: the largest record offset, the latency each way and the record shift at their limits. The audio
		// thread keeps the played positions for it, so a new offset applies without resizing them.
		constexpr int64_t g_maxRecordOffset = 3 * g_maxLatency;
		constexpr auto g_reconnectInterval = std::chrono::milliseconds(500); // between tries to open a lost device
		constexpr double g_testSignalFrequency = 1000.0;                     // audio.testSignal's sine, in Hz
		constexpr double g_testSignalLevel = 0.1;                            // and its amplitude, -20 dBFS
		// While a fallback plays, between tries of a lost device that its backend lists as unavailable without knowing
		// whether it is there (Backend::listsPresence): each try interrupts the fallback.
		constexpr auto g_uncertainReconnectInterval = std::chrono::seconds(3);

		Json statusSchema()
		{
			return Json::parse(R"({"type": "object",
			"properties": {"device": {"type": ["object", "null"]}, "running": {"type": "boolean"},
				"position": {"type": "integer"}, "projectSampleRate": {"type": "number"},
				"recordBitDepth": {"type": "string"},
				"capturedFrames": {"type": "integer"}, "droppedFrames": {"type": "integer"},
				"playbackDropouts": {"type": "integer"},
				"processing": {"type": "object", "properties": {"multiProcessing": {"type": "boolean"},
					"threads": {"type": "integer"}, "activeThreads": {"type": "integer"},
					"limitedBy": {"type": ["string", "null"],
						"enum": [null, "multiProcessing", "hardware", "realtime", "system"]}},
					"required": ["multiProcessing", "threads", "activeThreads", "limitedBy"]},
				"lost": {"type": ["object", "null"], "properties": {"backend": {"type": "string"},
					"device": {"type": "string"}, "name": {"type": "string"}, "reason": {"type": "string"},
					"restart": {"type": "boolean"}},
					"required": ["backend", "device", "name", "reason", "restart"]},
				"failed": {"type": ["object", "null"], "properties": {"backend": {"type": "string"},
					"device": {"type": "string"}, "reason": {"type": "string"}},
					"required": ["backend", "device", "reason"]},
				"testSignal": {"type": "object", "properties": {"playing": {"type": "boolean"},
					"available": {"type": "boolean"}}, "required": ["playing", "available"]},
				"prefetch": {"type": "object", "properties": {
					"level": {"type": "string", "enum": ["off", "low", "normal", "high", "extra"]},
					"latency": {"type": "integer"}, "channels": {"type": "integer"},
					"dropouts": {"type": "integer"}, "latencies": {"type": "object", "properties": {
						"low": {"type": "integer"}, "normal": {"type": "integer"}, "high": {"type": "integer"},
						"extra": {"type": "integer"}}, "required": ["low", "normal", "high", "extra"]}},
					"required": ["level", "latency", "channels", "dropouts", "latencies"]}},
			"required": ["device", "running", "position", "projectSampleRate", "recordBitDepth", "capturedFrames",
				"droppedFrames", "playbackDropouts", "processing", "lost", "failed", "testSignal", "prefetch"]})");
		}

		// Whether the test signal can play on the bus as the main mix: a stereo output bus of its own.
		bool playsTestSignal(const RenderBus& bus)
		{
			return bus.direction == BusDirection::Output && bus.format == ChannelFormat::Stereo && bus.parent < 0;
		}

		bool supports(const audio::DeviceInfo& info, double sampleRate)
		{
			return std::find(info.sampleRates.begin(), info.sampleRates.end(), sampleRate) != info.sampleRates.end();
		}

		const char* startModeName(StartMode mode)
		{
			return g_startModes.at(static_cast<size_t>(mode));
		}

		Json transportSchema()
		{
			return Json::parse(R"({"type": "object",
			"properties": {"playing": {"type": "boolean"}, "recording": {"type": "boolean"},
				"countingIn": {"type": "boolean"}, "position": {"type": "integer"}, "start": {"type": "integer"},
				"left": {"type": "integer"}, "right": {"type": "integer"}, "cycle": {"type": "boolean"},
				"startMode": {"type": "string",
					"enum": ["cursor", "cycleStart", "selection", "selectionOrCycleStart"]},
				"returnToStart": {"type": "boolean"}, "punchIn": {"type": "boolean"},
				"punchOut": {"type": "boolean"}, "lockPunchToLocators": {"type": "boolean"},
				"punchInPosition": {"type": "integer"}, "punchOutPosition": {"type": "integer"},
				"preRoll": {"type": "boolean"}, "preRollAmount": {"type": "integer"},
				"postRoll": {"type": "boolean"}, "postRollAmount": {"type": "integer"},
				"metronome": {"type": "boolean"}, "videoFollowsEditing": {"type": "boolean"},
				"audioRecordMode": {"type": "string", "enum": ["keepHistory", "cycleHistoryReplace", "replace"]},
				"midiRecordMode": {"type": "string", "enum": ["newParts", "merge", "replace"]},
				"midiCycleRecordMode": {"type": "string",
					"enum": ["mix", "overwrite", "keepLast", "stacked", "mixStacked"]},
				"recordMode": {"type": "string", "enum": ["punchInOut", "reRecord"]},
				"recordStart": {"type": "string", "enum": ["cursor", "leftLocator", "selection"]},
				"lockRecord": {"type": "boolean"}, "recordWaiting": {"type": "boolean"}, "laps": {"type": "integer"},
				"locates": {"type": "integer"}, "arrangerJumps": {"type": "integer"},
				"arrangerJumpFrom": {"type": "integer"},
				"arranger": {"type": "object", "properties": {"step": {"type": "integer"},
					"repeat": {"type": "integer"}, "event": {"type": "integer"}}}},
			"required": ["playing", "recording", "countingIn", "position", "start", "left", "right", "cycle", "startMode",
				"returnToStart", "punchIn", "punchOut", "lockPunchToLocators", "punchInPosition", "punchOutPosition",
				"preRoll", "preRollAmount", "postRoll", "postRollAmount", "metronome", "videoFollowsEditing", "audioRecordMode",
				"midiRecordMode", "midiCycleRecordMode", "recordMode", "recordStart", "lockRecord", "recordWaiting",
				"laps", "locates", "arrangerJumps", "arrangerJumpFrom", "arranger"]})");
		}

		Json noParameters()
		{
			return CommandInfo{}.parameters;
		}

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		Json toJson(const audio::DeviceInfo& info)
		{
			Json clockSource = nullptr;
			if (info.clockSource >= 0 && static_cast<size_t>(info.clockSource) < info.clockSources.size())
				clockSource = info.clockSources[static_cast<size_t>(info.clockSource)];
			return {{"id", info.id}, {"name", info.name}, {"inputs", info.inputs}, {"outputs", info.outputs},
				{"sampleRates", info.sampleRates}, {"blockSizes", info.blockSizes}, {"clockSources", info.clockSources},
				{"clockSource", clockSource}, {"controlPanel", info.controlPanel},
				{"available", info.unavailableReason.empty()},
				{"unavailableReason", info.unavailableReason.empty() ? Json() : Json(info.unavailableReason)},
				{"canMonitorDirectly", info.canMonitorDirectly}};
		}

		// A device's port names: its channel names, "Input 3" or "Output 3" where it has none, " #2" and so on after
		// names that repeat, so that each one names one port.
		std::vector<std::string> portNames(std::vector<std::string> names, int channels, const std::string& generic)
		{
			names.resize(static_cast<size_t>(std::max(channels, 0)));
			for (size_t i = 0; i < names.size(); ++i)
			{
				if (names[i].empty())
					names[i] = generic + std::to_string(i + 1);
				const auto before = names.begin() + static_cast<std::ptrdiff_t>(i);
				const std::string base = names[i];
				for (int n = 2; std::find(names.begin(), before, names[i]) != before; ++n)
					names[i] = base + " #" + std::to_string(n);
			}
			return names;
		}

		// The device channel each channel of each bus uses, or -1: ports by name; a bus without ports the next ones
		// in bus order, as many as the busses of its direction before it have channels are skipped; a child bus its
		// parent's.
		std::vector<std::vector<int>> devicePorts(const std::vector<RenderBus>& busses,
			const std::vector<std::string>& inputs, const std::vector<std::string>& outputs)
		{
			std::vector<std::vector<int>> result(busses.size());
			std::array<int, 2> next{}; // per direction, the first port of the next bus without ports
			for (size_t b = 0; b < busses.size(); ++b)
			{
				const RenderBus& bus = busses[b];
				if (bus.parentChannel != 0)
				{
					result[b].assign(static_cast<size_t>(channelCount(bus.format)), -1);
					continue;
				}
				if (bus.parent >= 0)
					continue;
				if (bus.cue)
				{
					const int channels = channelCount(bus.format);
					result[b].assign(static_cast<size_t>(channels), -1);
					for (int c = 0; c < channels && static_cast<size_t>(c) < bus.ports.size(); ++c)
					{
						const auto found = std::find(outputs.begin(), outputs.end(), bus.ports[static_cast<size_t>(c)]);
						if (found != outputs.end())
							result[b][static_cast<size_t>(c)] = static_cast<int>(found - outputs.begin());
					}
					continue;
				}
				const bool input = bus.direction == BusDirection::Input;
				const std::vector<std::string>& names = input ? inputs : outputs;
				int& first = next[input ? 0 : 1];
				const int channels = channelCount(bus.format);
				for (int c = 0; c < channels; ++c)
				{
					int port = first + c < static_cast<int>(names.size()) ? first + c : -1;
					if (!bus.ports.empty())
					{
						const auto found = std::find(names.begin(), names.end(), bus.ports[static_cast<size_t>(c)]);
						port = found != names.end() ? static_cast<int>(found - names.begin()) : -1;
					}
					result[b].push_back(port);
				}
				first += channels;
			}
			for (size_t b = 0; b < busses.size(); ++b)
				if (busses[b].parent >= 0)
					for (const int channel : busses[b].parentChannels)
						result[b].push_back(
							result[static_cast<size_t>(busses[b].parent)][static_cast<size_t>(channel)]);
			return result;
		}

		// The node that plays a track's input from the control room, or -1 (graph::describe).
		int roomInputNode(const graph::GraphDesc& desc, ObjectId channel)
		{
			for (size_t n = 0; n < desc.nodes.size(); ++n)
				if (desc.nodes[n].kind == graph::NodeKind::ControlRoomInput && desc.nodes[n].object == channel)
					return static_cast<int>(n);
			return -1;
		}

		const processors::BuiltinInfo& generatorInfo(const std::string& id)
		{
			const processors::BuiltinInfo* info = processors::findBuiltin(id);
			require(info != nullptr, "no built-in processor " + id);
			require(!info->instrument, id + " is not a generator");
			return *info;
		}
	}

	AudioEngine::AudioEngine(rt::SnapshotPublisher<RenderSnapshot>& snapshots, const settings::Store& settings,
		std::vector<std::unique_ptr<audio::Backend>> backends,
		std::vector<std::unique_ptr<gnubase::midi::Backend>> midiBackends)
		: m_snapshots(snapshots), m_settings(settings), m_backends(std::move(backends)),
		  m_recorder(
			  [this](const std::string& name, const Json& data)
			  {
				  if (m_engine == nullptr)
					  return;
				  if (name == "recording.finished")
					  m_engine->post("recording.add", data); // one undo step that adds the takes
				  else
					  m_engine->broadcast(name, data);
			  }),
		  m_midi(settings, std::move(midiBackends)), m_midiInput(graph::g_maxEventsPerBlock),
		  m_portInputs(graph::g_maxEventsPerBlock), m_generatorEvents(graph::g_maxEventsPerBlock),
		  m_generatorOut(graph::g_maxEventsPerBlock)
	{
		for (audio::MidiBuffer& buffer : m_padOutput)
			buffer = audio::MidiBuffer(graph::g_maxEventsPerBlock);
		// A render's engine registers no commands, so it is handed its ports here (#3334).
		m_sync.usePorts(m_midi);
	}

	AudioEngine::~AudioEngine()
	{
		{
			const std::scoped_lock lock(m_reconnectMutex);
			m_stopReconnecting = true;
		}
		m_reconnectWake.notify_all();
		if (m_reconnectThread.joinable())
			m_reconnectThread.join();
		stopDevice();
		// Before the members its jobs use, such as m_updatingPlugins.
		m_slots.reset();
		// A render job must not wait for a disk that doesn't answer, wherever it ends: a read ahead may be stuck also
		// where the render itself wasn't waiting for one (#3193). A disk that answers is done with its reads by then.
		if (m_renderJob != nullptr)
			m_playback.abandonReads(!m_playback.waitUntilBuffered(std::chrono::seconds(1)));
	}

	void AudioEngine::waitForDevice()
	{
		m_waitingForDevice = true;
		if (m_reconnectThread.joinable())
			return;
		// ponytail: polls every backend the same way; a backend that announces returning devices could post at once.
		m_reconnectThread = std::thread(
			[this]
			{
				std::unique_lock lock(m_reconnectMutex);
				while (!m_reconnectWake.wait_for(lock, g_reconnectInterval, [this] { return m_stopReconnecting; }))
					if (m_waitingForDevice && m_engine != nullptr && !m_reconnecting.exchange(true))
						m_engine->post(
							"audio.reconnect", Json::object(), [this](const Result&) { m_reconnecting = false; });
			});
	}

	void AudioEngine::stopDevice()
	{
		if (m_device)
			m_device->stop();
		m_deviceRunning = false;
		stopPrefetching();
		abortMeasurement();
		abortHardware();
		if (m_slots)
			m_slots->wake(); // no graph runs any more
		stopCueing();
	}

	void AudioEngine::cue(time::Samples position, bool playing, time::Samples window, bool wait, time::Samples enter,
		time::Samples playsOn, bool starting, bool timecode)
	{
		Playback::Cue cue;
		cue.position = position;
		cue.playing = playing;
		cue.settings = m_transport.settings();
		cue.window = window;
		// A copy made under the lock, not a default CueState assigned to, whose plan is allocated only to be dropped.
		const CueState state = [this]
		{
			const std::scoped_lock lock(m_cueMutex);
			return m_cueState; // keeps the plan it returns alive while this cues
		}();
		// A consistent pair: the state and the plan of the generation its indices walk (#885).
		const auto [plan, arrangerState] = cuePlan(state);
		if (plan != nullptr)
		{
			cue.arranger = plan;
			cue.arrangerState = arrangerState;
		}
		else
		{
			// An exact cue primes where playback goes: ground the state in the newest plan instead of skipping.
			cue.arranger = state.arranger.get();
			cue.arrangerState = arrangerState;
			cue.arrangerState.entering = true;
		}
		if (m_linear)
			cue.arranger = nullptr;
		cue.enter = enter;
		cue.playsOn = playsOn;
		cue.starting = starting;
		if (timecode)
			placeAtTimecode(cue, position);
		m_playback.cue(cue);
		if (wait)
			m_playback.waitUntilBuffered(g_startWait);
	}

	void AudioEngine::startCueing()
	{
		m_cueing = true;
		std::function<void()> hook;
		{
			const std::scoped_lock lock(m_cueStartHookMutex);
			hook = m_cueStartHook;
		}
		// Taken before the device starts, not when the thread first runs, which may be after the audio thread changed
		// them: such a change would never be announced (#1886).
		m_cueThread = std::thread(
			[this, changes = m_transport.changes(), activity = m_midi.activity(), laps = m_transport.laps(),
				turns = m_transport.arrangerJumps(), hook = std::move(hook)]() mutable
			{
				// For tests, before the thread reads anything: one that holds it back here lets the audio thread change
				// what the counts above count first, however the threads are scheduled (#1889).
				if (hook)
					hook();
				auto activityTaken = std::chrono::steady_clock::now();
				auto valuesTaken = activityTaken;
				auto metersTaken = activityTaken;
				auto displayTaken = activityTaken;
				time::Samples displayed = -1;
				Json metersPosted;
				// What the command thread brings up to date in one run, however often it changed, goes to it once: when
				// the last one still waits, a later pass posts it (#3172).
				const auto free = [this](const char* command)
				{ return m_engine != nullptr && !m_engine->waits(command); };
				while (m_cueing)
				{
					// The audio thread changed what it plays or records, maybe on its own: the command thread syncs.
					if (const uint64_t now = m_transport.changes(); now != changes && free("transport.update"))
					{
						changes = now;
						m_engine->post("transport.update");
					}
					// What the chord pads' remote keys did goes to the command thread, which applies it (#1089).
					if (Json events = padEvents(); !events.is_null() && m_engine != nullptr)
						m_engine->post("chordPads.remoteInput", {{"events", std::move(events)}});
					// What came in on the quick controls' remote control inputs goes there too (#195).
					if (RemoteEvents remote = remoteControlEvents(); m_engine != nullptr)
					{
						// When they came in, so that a busy command thread neither joins nor splits movements (#2936).
						const double time = std::chrono::duration<double, std::milli>(
							std::chrono::steady_clock::now().time_since_epoch())
												.count();
						if (!remote.controlChanges.is_null())
						{
							m_engine->post(
								"quickControl.remoteInput", {{"events", remote.controlChanges}, {"time", time}});
							m_engine->post("quickControl.globalRemoteInput",
								{{"events", std::move(remote.controlChanges)}, {"time", time}});
						}
						if (!remote.messages.is_null())
							m_engine->post(
								"genericRemote.remoteInput", {{"events", std::move(remote.messages)}, {"time", time}});
						if (!remote.mackie.is_null())
							m_engine->post(
								"mackieControl.remoteInput", {{"events", std::move(remote.mackie)}, {"time", time}});
						if (!remote.surfaces.is_null())
							m_engine->post("controllerSurface.remoteInput",
								{{"events", std::move(remote.surfaces)}, {"time", time}});
					}
					// What the slots' plugins changed themselves and their gestures, for touch automation (#70).
					postPluginChanges();
					// MIDI input arrived: the command thread announces it (midi.activity), at most every
					// g_activityInterval.
					if (const auto now = std::chrono::steady_clock::now(); m_midi.activity() != activity &&
						now - activityTaken >= g_activityInterval && free("midi.activity"))
					{
						activity = m_midi.activity();
						activityTaken = now;
						m_engine->post("midi.activity");
					}
					// Controller input waits for the command thread to write it onto automation tracks. Clearing it
					// here keeps one command per batch; a message that arrives meanwhile sets it again.
					if (free("automation.writeInput") &&
						m_controllerInputPending.exchange(false, std::memory_order_acq_rel))
						m_engine->post("automation.writeInput");
					// A cycle lap or an arranger turn ends the write passes that ran before it: the command thread
					// punches them out, instead of waiting for the lane's next write (#2461). Posted after the changes
					// that happened before the lap, so that the pass keeps them and the lap ends it after them.
					if (const uint64_t lapped = m_transport.laps(), turned = m_transport.arrangerJumps();
						(lapped != laps || turned != turns) && free("automation.syncLaps"))
					{
						laps = lapped;
						turns = turned;
						m_engine->post("automation.syncLaps");
					}
					// While it plays (rolling(), as playing() is the command thread's), the command thread announces
					// what the automation plays, for the controls to show.
					if (const auto now = std::chrono::steady_clock::now(); m_engine != nullptr && m_playsAutomation &&
						m_transport.rolling() && now - valuesTaken >= g_valuesInterval)
					{
						valuesTaken = now;
						if (m_waitsForFaderWrites && m_waitsForFaderWrites() && free("automation.syncLaps"))
							m_engine->post("automation.syncLaps");
						if (m_playsAutomation() && free("automation.syncValues"))
							m_engine->post("automation.syncValues");
					}
					// The Mackie Control devices' displays follow the cursor (#194), as often. At most one refresh
					// waits on the command thread (#3243): one run brings the display up to date, and winding goes by
					// the time that has passed, so what runs left out loses nothing. The position shown is noted
					// only when the command is posted, so that the last position still shows after the cursor stops.
					if (const midi::RemoteDisplay display = m_remoteDisplay.load(std::memory_order_relaxed);
						m_engine != nullptr && display != midi::RemoteDisplay::Off)
						if (const auto now = std::chrono::steady_clock::now(); now - displayTaken >= g_valuesInterval)
						{
							displayTaken = now;
							const time::Samples position = m_transport.position();
							if ((display == midi::RemoteDisplay::Always || position != displayed) &&
								free("mackieControl.refresh"))
							{
								m_engine->post("mackieControl.refresh");
								displayed = position;
							}
						}
					// The control room's meters, at most every g_activityInterval, when they changed: its signal meter
					// and the sources' indicators, announced as controlRoom.meters (meter.get's controlRoom).
					if (const auto now = std::chrono::steady_clock::now(); m_controlRoom.enabled() &&
						now - metersTaken >= g_activityInterval && free("controlRoom.meters"))
					{
						metersTaken = now;
						if (m_controlRoom.meters() != metersPosted)
						{
							metersPosted = m_controlRoom.meters();
							m_engine->post("controlRoom.meters");
						}
					}
					m_link.poll();
					m_sync.poll();
					Playback::Cue cue;
					cue.window = static_cast<time::Samples>(g_cueSeconds * m_device->format().sampleRate);
					std::pair<uint64_t, time::Samples> chaseAnswer{
						0, 0}; // the chase cued under the lock, answered after it
					CuedChase* chase = nullptr;
					{
						// Held while it cues, and taken by cueStart before it announces a start, so that a cue made
						// before a start doesn't come after its exact cue. The state is only read under m_cueMutex, so
						// what only touches it doesn't wait while this opens streams: sent() for most transport
						// commands, syncTransport() and a rebuild's new arranger plan. Playback's own mutex, held while
						// this opens streams, still makes Playback::setTracks in a rebuild and the command thread's
						// exact cues (transport.play, transport.locate, a recording from stop) wait for it, as
						// m_cueOrderMutex makes cueStart wait.
						const std::scoped_lock order(m_cueOrderMutex);
						const CueState state = [this]
						{
							const std::scoped_lock lock(m_cueMutex);
							return m_cueState; // keeps the arranger plans alive while it cues
						}();
						cue.settings = state.settings;
						// The plan of the generation the transport's published state walks, not the newest one: a
						// chain edit the audio thread hasn't played yet must not make this cue walk the new plan
						// with the old plan's indices (#885).
						const auto [plan, arrangerState] = cuePlan(state);
						cue.arranger = plan;
						cue.arrangerState = arrangerState;
						// Read first: a request seen applied then shows where the audio thread went (transport.h). The
						// count-in comes before the cursor because it ends after the cursor has moved.
						const uint64_t applied = m_transport.appliedRequests();
						const bool rolling = m_transport.rolling();
						const time::Samples countInStart = m_transport.countInStart();
						cue.position = m_transport.position();
						// As playing while the audio thread still plays, as until it applies a stop: an exact cue
						// would take the voices it reads (CueState::playsOn).
						cue.playing = state.playing || rolling;
						// At a locate the command thread has cued and not sent yet, as its cue did but over this
						// window: exactly there, keeping the voices the transport plays on from (#1136). At a start the
						// command thread cued, until the audio thread plays from there, and while it counts in, where
						// playback starts after it; either may begin while this cues: the voice it reads stays.
						if (state.locate >= 0)
						{
							cue.playsOn = state.playsOn(applied, countInStart, cue.position, rolling);
							cue.position = state.locate;
							cue.playing = false;
						}
						else if (state.start >= 0 && applied < state.startRequests)
						{
							cue.position = state.start;
							cue.enter = state.enter;
							cue.playing = true;
							cue.starting = true;
						}
						else if (countInStart >= 0)
						{
							cue.position = countInStart;
							cue.playing = true;
							cue.starting = true;
						}
						// A generation neither kept plan has: skip this pass, the next one catches up (#885).
						if (plan != nullptr)
							m_playback.cue(cue);
						// External sync's or Ableton Link's start or move (#2318): while the follower waits for its
						// cue, cue where it will move playback. The wait for the voices and the answer go after the
						// lock's scope below, so that a start on the command thread doesn't wait for them.
						CuedChase& link = m_link.chase();
						chase = link.target().second != 0 ? &link : &m_sync.chase();
						const auto [chaseTarget, chaseSequence] = chase->target();
						if (chaseSequence != 0 && plan != nullptr)
						{
							Playback::Cue follow = cue;
							follow.playing = true;
							follow.starting = true;
							placeAtTimecode(follow, chaseTarget);
							m_playback.cue(follow);
							chaseAnswer = {chaseSequence, chaseTarget};
						}
					}
					if (chaseAnswer.first != 0)
					{
						m_playback.waitUntilBuffered(g_followCueWait);
						chase->acknowledge(chaseAnswer.first, chaseAnswer.second);
					}
					m_audition.cue(cue.window, true);
					postAuditionEnd();
					std::this_thread::sleep_for(g_cueInterval);
				}
			});
	}

	void AudioEngine::cueStart(time::Samples start, time::Samples enter)
	{
		const std::scoped_lock order(m_cueOrderMutex); // after the cue the cue thread may be making (startCueing)
		const std::scoped_lock lock(m_cueMutex);
		m_cueState.start = start;
		m_cueState.enter = enter;
		m_cueState.startRequests = m_transport.sentRequests() + 1;
		m_cueState.playing = true; // until sent() reads the transport, also when the start is applied before it
	}

	void AudioEngine::cueLocate(time::Samples position)
	{
		const std::scoped_lock order(m_cueOrderMutex); // after a cue the cue thread may be making for the old position
		const std::scoped_lock lock(m_cueMutex);
		m_cueState.locate = position;
	}

	time::Samples AudioEngine::playsOn()
	{
		const CueState state = [this]
		{
			const std::scoped_lock lock(m_cueMutex);
			return m_cueState;
		}();
		const uint64_t applied = m_transport.appliedRequests(); // in the order the cue thread reads them
		const bool rolling = m_transport.rolling();
		const time::Samples countInStart = m_transport.countInStart();
		return state.playsOn(applied, countInStart, m_transport.position(), rolling);
	}

	void AudioEngine::rotatePlans(const std::shared_ptr<const ArrangerPlan>& newest)
	{
		const std::scoped_lock lock(m_cueMutex);
		if (m_cueState.arranger == newest)
			return;
		// Keep the plan the transport's published state walks, so the audio thread's next re-entry finds it to remap
		// from and the cue thread finds it to walk; free what is neither, here on the command thread (#885). The
		// generation is published modulo g_arrangerGenerations: a match keeps a plan too many rather than freeing one
		// still in use.
		const uint64_t played = m_transport.arrangerAndGeneration().second;
		if (m_cueState.arranger->generation % g_arrangerGenerations == played)
			m_cueState.previousArranger = m_cueState.arranger;
		else if (m_cueState.previousArranger != nullptr &&
			m_cueState.previousArranger->generation % g_arrangerGenerations != played)
			m_cueState.previousArranger = nullptr;
		m_cueState.arranger = newest;
	}

	std::pair<const ArrangerPlan*, ArrangerState> AudioEngine::cuePlan(const CueState& state) const
	{
		const auto [arrangerState, generation] = m_transport.arrangerAndGeneration();
		const ArrangerPlan* const newest = state.arranger.get();
		if (const ArrangerPlan* plan = planOfGeneration(newest, state.previousArranger.get(), generation))
			return {plan, arrangerState};
		if (newest != nullptr && !newest->plays())
			return {newest, arrangerState}; // nothing walks a chain: the state's indices don't matter
		// The plan the state walks is neither of the two this keeps (a burst of edits inside one block): skip the
		// pass rather than guess - a missed cue cycle is harmless, a wrong cue is not (#885).
		return {nullptr, arrangerState};
	}

	void AudioEngine::startDevice()
	{
		m_midi.clear(); // input that waited while no device ran is stale
		m_meter.stopped();
		m_link.restartClock();
		applyPrefetch(true);
		startCueing();
		const auto runs = [this](bool running)
		{
			const std::scoped_lock lock(m_hardwareAccess.mutex);
			m_hardwareAccess.running = running;
		};
		runs(true); // before the first block
		try
		{
			m_device->start(*this);
			m_deviceRunning = true;
		}
		catch (...)
		{
			runs(false);
			stopCueing(); // a later start would start a second cue thread
			m_prefetchThreads.reset();
			throw;
		}
	}

	void AudioEngine::collectPluginChanges()
	{
		using Kind = plugins::ParameterChange::Kind;
		plugins::ParameterChange change;
		while (m_parameterChanges.tryPop(change))
		{
			uint64_t session = 0;
			if (change.kind == Kind::GestureBegin)
			{
				if (m_openPluginGestures++ == 0)
					++m_pluginGestureSession;
				session = m_pluginGestureSession;
			}
			else
			{
				// Concurrent gestures share a session, so that their commands join one undo step, also a change
				// without a gesture of its own while one is open.
				if (m_openPluginGestures > 0)
					session = m_pluginGestureSession;
				// An end without a gesture had its begin dropped, so it was never counted, or the slot ended it before.
				if (change.kind == Kind::GestureEnd && change.gesture != 0 && m_openPluginGestures > 0)
					--m_openPluginGestures;
			}
			// A value that writes no automation point of its own replaces the one of its parameter that waits: one
			// that isn't recorded, or one of a stopped transport.
			const auto [last, first] =
				m_lastWaiting.try_emplace({change.slot, change.parameter}, m_waitingChanges.size());
			if (!first)
			{
				WaitingChange& before = m_waitingChanges[last->second];
				if (change.kind == Kind::Value && before.change.kind == Kind::Value && before.session == session &&
					before.change.gesture == change.gesture && before.change.record == change.record &&
					(!change.record ||
						(!before.change.stamp.playing && !change.stamp.playing &&
							before.change.stamp.locates == change.stamp.locates)))
				{
					before.change = change;
					continue;
				}
				last->second = m_waitingChanges.size();
			}
			m_waitingChanges.push_back({change, session});
		}
	}

	std::vector<Json> AudioEngine::takePluginChanges()
	{
		// The cue thread and, before a stop or jump punches the write passes out, the command thread drain this (#70).
		const std::scoped_lock lock(m_pluginChangesMutex);
		collectPluginChanges();
		// One command per gesture session, which is an undo step of its own, and slot, with each parameter's changes in
		// the order they happened, which is what a write needs; the order of the parameters doesn't matter. When more
		// sessions waited than g_waitingSessions, the last command has the rest, so that there are never many (#3172).
		struct Group
		{
			uint64_t session = 0;
			std::map<uint64_t, std::map<uint32_t, Json>> slots; // the changes by slot and parameter
		};
		std::deque<Group> groups; // grows without moving the groups
		for (const WaitingChange& waiting : m_waitingChanges)
		{
			const plugins::ParameterChange& each = waiting.change;
			if (groups.empty() ||
				(waiting.session != 0 && waiting.session != groups.back().session && groups.size() < g_waitingSessions))
				groups.emplace_back();
			if (waiting.session != 0)
				groups.back().session = waiting.session;
			const char* kind = "value";
			if (each.kind == plugins::ParameterChange::Kind::GestureBegin)
				kind = "begin";
			else if (each.kind == plugins::ParameterChange::Kind::GestureEnd)
				kind = "end";
			Json& changes = groups.back().slots[each.slot][each.parameter];
			changes.push_back({{"kind", kind}, {"value", each.value}, {"position", each.stamp.position},
				{"playing", each.stamp.playing}, {"lap", each.stamp.lap}, {"arrangerJumps", each.stamp.arrangerJumps},
				{"locates", each.stamp.locates}, {"lapFrom", each.stamp.lapFrom},
				{"arrangerJumpFrom", each.stamp.arrangerJumpFrom}, {"gesture", each.gesture}, {"record", each.record}});
		}
		m_waitingChanges.clear();
		m_lastWaiting.clear();
		std::vector<Json> commands;
		for (Group& group : groups)
			for (auto& [slot, parameters] : group.slots)
			{
				Json command;
				for (auto& [parameter, changes] : parameters)
				{
					Json entry = {{"parameter", parameter}, {"changes", std::move(changes)}};
					if (command.is_null())
						command = std::move(entry);
					else
						command["more"].push_back(std::move(entry));
				}
				command["slot"] = slot;
				command["merge"] =
					group.session != 0 ? "plugin gestures " + std::to_string(group.session) : std::string();
				commands.push_back(std::move(command));
			}
		return commands;
	}

	void AudioEngine::postPluginChanges()
	{
		if (m_engine == nullptr)
			return;
		bool waiting = false;
		{
			// Taken from the audio thread's queue also while a command waits, as that queue drops them once it is full.
			const std::scoped_lock lock(m_pluginChangesMutex);
			collectPluginChanges();
			waiting = !m_waitingChanges.empty();
		}
		if (waiting && !m_engine->waits("automation.takePluginChanges"))
			m_engine->post("automation.takePluginChanges");
	}

	Json AudioEngine::padEvents()
	{
		static constexpr std::array<const char*, 7> kinds = {
			"triggered", "released", "modifier", "note", "player", "control", "controlInput"};
		Json events;
		MidiPorts::PadEvent event;
		while (m_midi.takePadEvent(event))
		{
			Json each = {
				{"kind", kinds.at(static_cast<size_t>(event.kind))}, {"key", event.key}, {"velocity", event.velocity}};
			if (event.pad != MidiPorts::PadEvent::g_noPad)
				each["pad"] = event.pad;
			events.push_back(std::move(each));
		}
		return events;
	}

	AudioEngine::RemoteEvents AudioEngine::remoteControlEvents()
	{
		RemoteEvents events;
		MidiPorts::RemoteControlEvent event;
		while (m_midi.takeRemoteControl(event))
		{
			const Json message = {{"status", event.status}, {"channel", event.channel}, {"data1", event.controller},
				{"data2", event.value}, {"port", event.port}};
			if (event.surface)
				events.surfaces.push_back(message);
			if (event.mackie)
			{
				events.mackie.push_back(message);
			}
			else if (event.remote)
			{
				if (event.status == 0xB0)
					events.controlChanges.push_back({{"channel", event.channel}, {"controller", event.controller},
						{"value", event.value}, {"port", event.port}});
				events.messages.push_back(message);
			}
		}
		return events;
	}

	void AudioEngine::setCueStartHook(std::function<void()> hook)
	{
		const std::scoped_lock lock(m_cueStartHookMutex);
		m_cueStartHook = std::move(hook);
	}

	void AudioEngine::setLocateCuedHook(std::function<void()> hook)
	{
		const std::scoped_lock lock(m_locateCuedHookMutex);
		m_locateCuedHook = std::move(hook);
	}

	void AudioEngine::stopCueing()
	{
		m_cueing = false;
		if (m_cueThread.joinable())
			m_cueThread.join();
	}

	void AudioEngine::setOpenFile(Playback::OpenFile open)
	{
		m_playback.setOpenFile(open);
		m_audition.setOpenFile(open);
		m_openFile = std::move(open);
	}

	bool AudioEngine::waitForDisk(std::function<void()> work)
	{
		std::packaged_task<void()> task(std::move(work));
		std::future<void> done = task.get_future();
		std::thread(std::move(task)).detach();
		const auto deadline = std::chrono::steady_clock::now() + m_offlineStreamWait.load();
		// If this throws, the job's private engine goes: a read stuck on the same disk mustn't hold it either.
		m_playback.abandonReads(true);
		while (done.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready)
		{
			m_renderJob->checkCancelled();
			if (std::chrono::steady_clock::now() >= deadline)
				return false;
		}
		m_playback.abandonReads(false);
		done.get();
		return true;
	}

	void AudioEngine::openInRenderJob(Playback::OpenFile open)
	{
		m_playback.setOpenFile(
			[this, open = std::move(open)](const std::string& path)
			{
				// Shared with the thread, which may still be opening the file when the job is over.
				// ponytail: an MP3 file is decoded to count its frames, so one of many hours could take longer than
				// the wait on a slow machine; wait on while the reader makes progress if that ever happens.
				const auto reader = std::make_shared<std::unique_ptr<AudioFileReader>>();
				if (!waitForDisk([open, path, reader] { *reader = open(path); }))
					throw CommandError(std::string(g_gaveUpReading) + path);
				return std::move(*reader);
			});
	}

	void AudioEngine::findMissingFiles()
	{
		// Of a disk that hangs only what is known by then: a file on it that the render plays fails it when it is
		// opened, and one that it doesn't play is no reason to.
		struct Missing
		{
			std::mutex mutex;
			std::set<std::string> files;
		};
		const auto missing = std::make_shared<Missing>();
		waitForDisk(
			[missing, files = m_playback.files()]
			{
				for (const std::string& file : files)
					if (std::error_code error; !std::filesystem::is_regular_file(std::filesystem::u8path(file), error))
					{
						const std::scoped_lock lock(missing->mutex);
						missing->files.insert(file);
					}
			});
		const std::scoped_lock lock(missing->mutex);
		m_missingFiles = missing->files;
	}

	void AudioEngine::requirePlayed()
	{
		std::set<std::string> files = m_playback.takeSilenced();
		files.merge(m_audition.takeSilenced());
		std::set<std::string> unread;
		for (const std::string& file : files)
		{
			// audio.render, which goes on where the last one ended, asks only now whether the file is missing.
			std::error_code error;
			const bool missing = m_renderJob != nullptr
				? m_missingFiles.count(file) != 0
				: !std::filesystem::is_regular_file(std::filesystem::u8path(file), error);
			if (!missing)
				unread.insert(file);
			else if (m_renderJob != nullptr)
				m_renderJob->missingFile(file);
		}
		for (auto& entry : m_instruments)
		{
			Instrument& instrument = entry.second;
			if (!instrument.player)
				continue;
			for (const size_t slot : instrument.player->takePlayed())
			{
				if (slot >= instrument.samples.size() || slot >= instrument.loaded.size() ||
					slot >= instrument.states.size())
					continue;
				const std::string& path = instrument.samples[slot];
				if (path.empty() || instrument.loaded[slot] != path)
					continue;
				if (instrument.states[slot] == processors::SampleStatus::Missing)
				{
					if (m_renderJob != nullptr)
						m_renderJob->missingFile(path);
				}
				else if (instrument.states[slot] == processors::SampleStatus::Unreadable)
				{
					unread.insert(path);
				}
			}
		}
		if (!unread.empty())
		{
			std::string list;
			for (const std::string& file : unread)
				list += (list.empty() ? "" : ", ") + file;
			throw CommandError(
				"the render couldn't read audio files, so it would have silence in their place: " + list);
		}
	}

	void AudioEngine::render(uint64_t frames, const std::function<void(uint32_t)>& rendered)
	{
		// Block by block, each after its streams are positioned and buffered: the same output every time. Between
		// blocks nothing reads the streams, so the cue is as for a stopped transport: exactly at the cursor.
		m_offline = true;
		const std::unique_ptr<bool, void (*)(bool*)> online(&m_offline, [](bool* offline) { *offline = false; });
		m_meter.stopped();
		// For tests. Otherwise the chains are processed in the blocks, so that the output doesn't depend on how far
		// ahead of a stop or a locate a thread got.
		const bool prefetches = m_waitForPrefetch && prefetchLevel().has_value();
		struct OfflineThreads
		{
			AudioEngine& engine;
			const bool on;
			OfflineThreads(AudioEngine& owner, bool start) : engine(owner), on(start)
			{
				if (on)
					engine.applyPrefetch(true);
			}
			~OfflineThreads()
			{
				if (on)
					engine.stopPrefetching();
			}
			OfflineThreads(const OfflineThreads&) = delete;
			OfflineThreads& operator=(const OfflineThreads&) = delete;
		};
		const OfflineThreads offlineThreads(*this, prefetches);
		const audio::DeviceFormat& format = m_device->format();
		// Another device's blocks: silent inputs and outputs of its format, at the positions it would play next.
		const auto channels =
			m_dummy != nullptr ? size_t{0} : static_cast<size_t>(format.inputChannels + format.outputChannels);
		std::vector<float> samples(channels * format.blockSize);
		std::vector<float*> buffers(channels);
		for (size_t c = 0; c < channels; ++c)
			buffers[c] = samples.data() + (c * format.blockSize);
		const audio::MidiBuffer midiIn;
		audio::MidiBuffer midiOut(g_offlineMidi);
		uint64_t position = m_device->position();
		// Waits for the samplers' stretches as for their samples: a round of the offline wait, a render job checking
		// for cancellation meanwhile (#1122).
		const auto waitForStretches = [this]
		{
			const auto deadline = std::chrono::steady_clock::now() + m_offlineSampleWait.load();
			for (;;)
			{
				if (m_renderJob != nullptr)
					m_renderJob->checkCancelled();
				const auto left =
					std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
				if (left <= std::chrono::milliseconds(0))
					return;
				const auto chunk = m_renderJob != nullptr ? std::min(left, std::chrono::milliseconds(50)) : left;
				if (m_warps.waitUntilStretched(chunk))
					return;
			}
		};
		// Every sampler plays its sample from the first block (#1180). A file whose read stalls fails the render
		// after the last round instead of holding it for good (#1343).
		// The error and the warnings name the files, so that a user knows where to look.
		for (int round = 1;; ++round)
		{
			const std::set<std::string> waiting = waitForSamples(m_offlineSampleWait);
			updateWarps();
			if (waiting.empty() && !warpsPending())
				break;
			// The files are there while a stretch still runs (#1122): wait for it as for a read.
			if (waiting.empty())
			{
				waitForStretches();
				updateWarps();
				if (!warpsPending())
					break;
			}
			std::string files;
			for (const std::string& file : waiting)
			{
				if (!files.empty())
					files += ", ";
				files += file;
			}
			if (files.empty())
				files = "the warped samples";
			if (round == g_offlineSampleRounds)
				throw CommandError("the render gave up waiting for the samplers' samples to be read: " + files);
			logging::warning("The render still waits for the samplers' samples to be read: {}", files);
		}
		// Frames that a disk doesn't deliver in time would be silence in the file: the render fails instead (#3193).
		const auto waitForStreams = [this](auto& streams)
		{
			const auto deadline = std::chrono::steady_clock::now() + m_offlineStreamWait.load();
			for (;;)
			{
				const auto left = std::max(std::chrono::milliseconds(0),
					std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()));
				// A render job checks for cancellation meanwhile.
				const bool buffered = streams.waitUntilBuffered(
					m_renderJob != nullptr ? std::min(left, std::chrono::milliseconds(50)) : left);
				if (buffered)
					return;
				if (m_renderJob != nullptr)
					m_renderJob->checkCancelled();
				if (left > std::chrono::milliseconds(0))
					continue;
				std::string files;
				for (const std::string& file : streams.unbuffered())
					files += (files.empty() ? "" : ", ") + file;
				if (files.empty()) // it answered just now
					continue;
				throw CommandError(g_gaveUpReading + files);
			}
		};
		m_playback.takeSilenced(); // what played as silence before this render is no failure of it
		m_audition.takeSilenced();
		for (auto& entry : m_instruments)
			if (entry.second.player)
				entry.second.player->takePlayed(); // likewise for the samples notes played before this render
		// External hardware plays from here on, as nothing but the disk streams is waited for now.
		const std::unique_ptr<AudioEngine, void (*)(AudioEngine*)> connection(m_hardware ? this : nullptr,
			[](AudioEngine* renderer) { renderer->m_hardwareEngine->disconnectHardware(*renderer->m_hardware); });
		if (m_hardware)
			m_hardwareEngine->connectHardware(m_hardware, *m_renderJob);
		for (uint64_t done = 0; done < frames;)
		{
			const auto block = static_cast<uint32_t>(std::min<uint64_t>(format.blockSize, frames - done));
			// With external hardware as far ahead as in real time, so that no block waits for many files to open.
			const auto window =
				m_hardware ? static_cast<time::Samples>(g_cueSeconds * format.sampleRate) : time::Samples{block};
			m_sync.poll(); // as the cue thread does while the device runs: announce a lock or a frame rate change
			const time::Samples countInStart = m_transport.countInStart(); // playback starts there after it
			if (prefetches && countInStart < 0 && m_transport.rolling())
				cue(m_transport.position(), true, static_cast<time::Samples>(g_cueSeconds * format.sampleRate), false);
			else
				cue(countInStart >= 0 ? countInStart : m_transport.position(), false, window, false);
			// External sync's start or move (#2318): cue where the follower will move playback, so that the block
			// it lands on plays with voices, not silence; answer it once they are buffered, before the block.
			const auto [chaseTarget, chaseSequence] = m_sync.chase().target();
			if (chaseSequence != 0)
				cue(chaseTarget, true, block, false, chaseTarget, -1, true, true);
			m_audition.cue(block, false);
			waitForStreams(m_playback);
			waitForStreams(m_audition);
			// The block takes the voices of that cue only while no prefetch thread is at work. A device plays on with
			// the old ones, as the cue looks seconds ahead, but these blocks may come faster than a stalled thread gets
			// on.
			while (prefetches && m_playback.stale() && !m_prefetch->pause())
				std::this_thread::sleep_for(std::chrono::microseconds(50));
			if (chaseSequence != 0)
				m_sync.chase().acknowledge(chaseSequence, chaseTarget);
			// And for the recorder's disk thread: a recording made offline loses no input (#531).
			if (!m_recorder.waitForChunks(g_offlineWait))
				logging::warning("The render didn't wait any longer for the recorder: input to record may be lost");
			if (m_hardware)
				m_hardware->begin(block, *m_renderJob);
			else
				waitForHardware(block);
			if (m_dummy != nullptr)
			{
				const std::scoped_lock lock(m_hardwareAccess.mutex); // render jobs connect between the blocks
				m_dummy->render(*this, block);
			}
			else
			{
				std::fill(samples.begin(), samples.end(), 0.0f);
				midiOut.clear();
				const rt::ScopedRealtimeContext realtime;
				process({buffers.data(), buffers.data() + format.inputChannels, block, position, hostTime(), midiIn,
					midiOut});
				position += block;
			}
			if (m_hardware)
			{
				m_midi.flush(); // so that the block's MIDI is there before its audio
				m_hardware->end(block);
			}
			done += block;
			postAuditionEnd(); // runs when the render is done
			requirePlayed();
			if (rendered)
				rendered(block);
		}
	}

	void AudioEngine::sync()
	{
		if (m_preview.takeEnded() && m_engine != nullptr)
			m_engine->broadcast("project.previewChanged", {{"playing", false}, {"file", m_preview.file()}});
		if (m_clickAudition && m_snapshots.latest().opened != m_opened)
			auditionClick(std::nullopt);
		// A new record bit depth is only announced, for the status line's record format.
		const std::string depth = m_snapshots.latest().recordBitDepth;
		bool announce = !m_recordBitDepth.empty() && depth != m_recordBitDepth;
		bool reopened = false;
		m_recordBitDepth = depth;
		// A new project sample rate: the device changes to it if it can, otherwise it plays faster or slower, as an
		// externally clocked one always does: its clock sets its rate (#405).
		const double rate = m_snapshots.latest().sampleRate;
		if (rate != m_projectRate)
		{
			const bool known = m_projectRate != 0.0; // not the first sync, which only learns the rate
			m_projectRate = rate;
			const Json& device = m_lost ? m_lost->parameters : m_parameters; // null without a device
			const bool follow = !device.is_object() || !device.value("externallyClocked", false);
			if (m_lost && follow)
				m_lost->parameters.erase("sampleRate"); // it returns at the new rate if it supports it
			if (follow && m_device && m_device->format().sampleRate != rate && supports(m_device->info(), rate))
			{
				if (!m_lost)
					m_parameters.erase("sampleRate"); // the engine chose it, not the user (#2473): setDevice picks
				try
				{
					// Retries the lost device, or reopens the fallback at the new rate. A device that was there and
					// doesn't start at it stays open and stopped: the project has changed all the same (#439).
					reset(m_lost.has_value());
				}
				catch (const std::exception& error)
				{
					logging::warning(
						"The audio device doesn't start at the project's new sample rate: {}", error.what());
				}
				reopened = true;
			}
			else if (follow && m_lost)
			{
				m_parameters.erase("sampleRate"); // it returns at the new rate if it supports it
			}
			// Also when the device stays as it is: the status line shows the project's rate and a mismatch.
			announce = announce || known;
		}
		if (announce && m_engine != nullptr)
			m_engine->broadcast("audio.changed", status());
		if (reopened)
			announceSlots(nullptr);
		const bool controlRoomMoved = m_controlRoom.sync(m_engine);
		// The level applies to the graph that plays; only the first one needs a graph with chains.
		const bool hadPrefetch = m_prefetchLevel.has_value();
		const bool prefetching = prefetchLevel().has_value();
		if (m_device && prefetchLevel() != m_prefetchLevel)
			applyPrefetch(m_device->running());
		if (m_device &&
			(m_snapshots.latest().revision != m_revision || autoMonitoring() != m_autoMonitoring || controlRoomMoved ||
				listenGains() != m_listenGains || m_settings.get(settings::g_audioMutePreSends) != m_mutePreSends ||
				meterPosition() != m_meterPosition || eqQuick() != m_eqQuick || deviceOutputs() != m_deviceOutputs ||
				m_settings.value("audio.externalEffects") != m_externalEffects ||
				m_settings.value("audio.externalInstruments") != m_externalInstruments ||
				m_settings.get(settings::g_editingTreatMutedAudioLikeDeleted) != m_treatMutedAudioLikeDeleted ||
				!(thruFilter() == m_thruFilter) ||
				m_settings.get(settings::g_midiRecordEnableThru) != m_recordEnableThru ||
				constrainLatency() != m_constrainLatency || constrainThreshold() != m_constrainThreshold ||
				(prefetching != hadPrefetch) ||
				(prefetching && m_slots && m_slots->openEditors() != m_prefetchEditors) ||
				(m_recordSourcesHeld && !recordsAudio())))
			rebuild();
		if (const std::optional<TransportState> restored = std::exchange(m_restoredTransport, std::nullopt))
			placeTransport(*restored);
		else
			retimeTransport(0); // what no new graph brought, as without a device
		updateRecorder();
		m_link.sync(m_snapshots.latest(), m_transport.position());
		{
			const RenderSnapshot& latest = m_snapshots.latest();
			m_sync.setProject(latest.frameRate, latest.sampleRate, latest.startTime);
		}
	}

	TransportState AudioEngine::transportState() const
	{
		const RenderSnapshot& snapshot = m_snapshots.latest();
		const TransportSettings& settings = m_transport.settings();
		const auto ticks = [&snapshot](time::Samples position)
		{ return time::gridTicks(position, snapshot.tempo, snapshot.sampleRate); };
		TransportState state;
		state.cursor = ticks(m_transport.position());
		state.left = ticks(settings.left);
		state.right = ticks(settings.right);
		state.cycle = settings.cycle;
		state.lockPunchToLocators = settings.lockPunchToLocators;
		state.punchInPosition = ticks(settings.punchInPosition);
		state.punchOutPosition = ticks(settings.punchOutPosition);
		state.punchIn = settings.punchIn;
		state.punchOut = settings.punchOut;
		state.preRoll = settings.preRoll;
		state.preRollSeconds = static_cast<double>(settings.preRollAmount) / snapshot.sampleRate;
		state.postRoll = settings.postRoll;
		state.postRollSeconds = static_cast<double>(settings.postRollAmount) / snapshot.sampleRate;
		return state;
	}

	void AudioEngine::placeTransport(const TransportState& state)
	{
		m_recordWhenLocked = false; // another project opened: a record that waited for the timecode is off
		const RenderSnapshot& snapshot = m_snapshots.latest();
		const auto samples = [&snapshot](time::Ticks position)
		{
			return std::clamp(snapshot.tempo.toSamples(position, snapshot.sampleRate), time::Samples{0}, g_maxPosition);
		};
		const auto amount = [&snapshot](double seconds)
		{
			const double frames = std::isfinite(seconds) ? seconds * snapshot.sampleRate : 0.0;
			return static_cast<time::Samples>(
				std::llround(std::clamp(frames, 0.0, static_cast<double>(g_maxRollAmount))));
		};
		const Json before = transportStatus();
		TransportSettings settings = m_transport.settings();
		settings.left = samples(state.left);
		settings.right = samples(state.right);
		settings.cycle = state.cycle;
		settings.lockPunchToLocators = state.lockPunchToLocators;
		settings.punchInPosition = samples(state.punchInPosition);
		settings.punchOutPosition = samples(state.punchOutPosition);
		settings.punchIn = state.punchIn;
		settings.punchOut = state.punchOut;
		settings.preRoll = state.preRoll;
		settings.preRollAmount = amount(state.preRollSeconds);
		settings.postRoll = state.postRoll;
		settings.postRollAmount = amount(state.postRollSeconds);
		m_transportTempo = snapshot.tempo;
		m_transportRate = snapshot.sampleRate;
		setTransportSettings(settings);
		if (const time::Samples cursor = samples(state.cursor); cursor != m_transport.position())
			locate({{"position", cursor}});
		m_transportMoved = m_transportMoved || transportStatus() != before;
	}

	void AudioEngine::retimeTransport(uint64_t program)
	{
		const RenderSnapshot& snapshot = m_snapshots.latest();
		if (snapshot.tempo == m_transportTempo && snapshot.sampleRate == m_transportRate)
			return;
		if (m_transportRate != 0.0)
		{
			// A full queue leaves it to the next sync.
			if (!m_transport.retime(std::make_shared<const Retiming>(
					Retiming{m_transportTempo, m_transportRate, snapshot.tempo, snapshot.sampleRate, program})))
				return;
			sent(true);
			m_transportMoved = true;
		}
		m_transportTempo = snapshot.tempo;
		m_transportRate = snapshot.sampleRate;
	}

	Json AudioEngine::takeTransportMove()
	{
		return std::exchange(m_transportMoved, false) ? transportStatus() : Json();
	}

	MidiFilter AudioEngine::thruFilter() const
	{
		MidiFilter filter = MidiFilter::fromJson(m_settings.value("midi.recordFilter"));
		filter.types = MidiFilter::fromJson(m_settings.value("midi.thruFilter")).types;
		return filter;
	}

	void AudioEngine::updateRecorder()
	{
		if (!m_device)
			return;
		m_midiLatency.store(std::clamp<int64_t>(static_cast<int64_t>(m_device->latency().output) + m_recordLatency, 0,
								g_maxRecordOffset),
			std::memory_order_relaxed);
		RecordSetup setup;
		if (m_describeRecording)
			setup = m_describeRecording();
		const double deviceRate = m_device->format().sampleRate;
		setup.mode = m_transport.settings().audioRecordMode;
		setup.preRecordFrames =
			std::llround(std::clamp(m_settings.get(settings::g_audioPreRecordSeconds), 0.0, 60.0) * deviceRate);
		setup.midiMode = m_transport.settings().midiRecordMode;
		setup.midiCycleMode = m_transport.settings().midiCycleRecordMode;
		if (const TransportSettings& transport = m_transport.settings();
			transport.cycle && transport.left < transport.right)
		{
			setup.cycleLeft = transport.left;
			setup.cycleRight = transport.right;
			// When recording punches out and in again in the cycle, a lap also goes from punch out to punch in.
			const time::Samples in = transport.punchInPoint();
			const time::Samples out = transport.punchOutPoint();
			if (transport.punchIn && transport.punchOut && !transport.lockRecord && transport.left <= in && in < out &&
				out <= transport.right)
			{
				setup.punchIn = in;
				setup.punchOut = out;
			}
		}
		setup.midiFilter = MidiFilter::fromJson(m_settings.value("midi.recordFilter"));
		setup.snapToBars = m_settings.get(settings::g_midiSnapPartsToBars);
		setup.catchFrames = std::llround(
			std::clamp(m_settings.get(settings::g_midiRecordCatchRange), 0.0, 1000.0) * deviceRate / 1000.0);
		setup.retrospective =
			static_cast<size_t>(std::max<int64_t>(m_settings.get(settings::g_midiRetrospectiveEvents), 0));
		setup.pauseFrames = std::llround(30.0 * deviceRate); // reference manual p. 354
		// Each channel of a track's file records the channel of what its input plays with the same number: the input
		// bus or the channel it records, after its processing (reference manual
		// pp. 472-473). A source with fewer channels gives the others its last one, so a mono input fills a stereo
		// track. A mono track that takes one channel of its input bus records that one.
		const RenderSnapshot& snapshot = m_snapshots.latest();
		for (const RenderChannel& channel : snapshot.channels)
			if (channel.type == TrackType::Midi || channel.type == TrackType::Instrument)
				setup.midiLatencyCompensation[channel.id] = channel.latencyCompensation;
		const std::vector<std::vector<int>> ports = devicePorts(snapshot.busses, m_inputPorts, m_outputPorts);
		const int deviceChannels = m_device->format().inputChannels;
		std::vector<RecordTrack> tracks;
		bool crowded = false; // a track that records a channel or bus the graph's channels had no room for
		for (RecordTrack& track : setup.tracks)
		{
			const auto channel = std::find_if(snapshot.channels.begin(), snapshot.channels.end(),
				[&track](const RenderChannel& candidate) { return candidate.track == track.track; });
			if (channel == snapshot.channels.end())
				continue;
			const int channels = channelCount(channel->format);
			const int first = std::max(channel->busChannel, 0);
			const auto source = std::find_if(m_recordSources.begin(), m_recordSources.end(),
				[&channel](const RecordSource& candidate) { return candidate.channel == channel->id; });
			const bool missing = source == m_recordSources.end();
			if (channel->input >= 0 && missing)
			{
				// An input bus that cannot fit still records its device ports, without bus processing.
				crowded = crowded || processedInput(snapshot, channel->input);
				const std::vector<int>& bus = ports.at(static_cast<size_t>(channel->input));
				for (int c = first; c < first + channels; ++c)
					track.ports.push_back(bus.empty() ? -1 : bus[std::min(static_cast<size_t>(c), bus.size() - 1)]);
				tracks.push_back(std::move(track));
				continue;
			}
			if (missing)
			{
				crowded = crowded || channel->input >= 0 || channel->inputMix.kind != RenderTarget::Kind::None;
				continue;
			}
			for (int c = first; c < first + channels; ++c)
				track.ports.push_back(deviceChannels + source->base + std::min(c, source->channels - 1));
			tracks.push_back(std::move(track));
		}
		setup.tracks = std::move(tracks);
		if (!(setup == m_recordSetup))
		{
			if (crowded)
				logging::warning("Recording: graph-fed inputs take more than {} channels; overflowing device inputs "
								 "record without bus processing, and other overflowing sources are not recorded",
					g_graphChannels);
			m_recordSetup = setup;
			m_recorder.setup(std::move(setup));
		}
	}

	// Default input busses keep the direct recording path. A child also prints its parent's processing.
	bool AudioEngine::processedInput(const RenderSnapshot& snapshot, int index) const
	{
		for (int i = index; i >= 0; i = snapshot.busses.at(static_cast<size_t>(i)).parent)
		{
			const RenderBus& bus = snapshot.busses.at(static_cast<size_t>(i));
			const auto kept = m_channelStates.find(bus.id);
			if (kept != m_channelStates.end() && kept->second->busGraphCapture)
				return true;
		}
		return false;
	}

	std::vector<AudioEngine::RecordSource> AudioEngine::recordSources(const RenderSnapshot& snapshot) const
	{
		std::vector<RecordSource> sources;
		std::bitset<g_graphChannels> taken; // the graph channels that a source has
		const auto take = [&taken](const RecordSource& source)
		{
			for (int c = 0; c < source.channels; ++c)
				taken.set(static_cast<size_t>(source.base) + static_cast<size_t>(c));
		};
		if (recordsAudio())
			for (RecordSource held : m_recordSources)
			{
				if (held.controlRoom)
					continue; // the snapshot gives the control room's again, with this graph's node
				if (std::any_of(sources.begin(), sources.end(),
						[&held](const RecordSource& previous) { return previous.source == held.source; }))
					continue; // tracks that share it
				held.channel = 0;
				held.node = -1;
				for (size_t b = 0; b < snapshot.busses.size(); ++b)
					if (snapshot.busses[b].id == held.source)
						held.node = static_cast<int>(b);
				for (size_t c = 0; c < snapshot.channels.size(); ++c)
					if (snapshot.channels[c].id == held.source)
						held.node = static_cast<int>(snapshot.busses.size() + c);
				take(held);
				sources.push_back(held);
			}
		for (size_t i = 0; i < snapshot.channels.size(); ++i)
		{
			const RenderChannel& channel = snapshot.channels[i];
			if (channel.type != TrackType::Audio || !channel.recordEnable ||
				(channel.input < 0 && channel.inputMix.kind == RenderTarget::Kind::None &&
					channel.controlRoomInput.kind == ControlRoomInput::Kind::None) ||
				(channel.input >= 0 && !processedInput(snapshot, channel.input)))
				continue;
			RecordSource source;
			source.channel = channel.id;
			source.deviceInput = channel.input >= 0;
			int channels = 0;
			if (channel.controlRoomInput.kind != ControlRoomInput::Kind::None)
			{
				// A track's input from the control room records its input node, after the channel's input gain and
				// phase and before its inserts (reference manual p. 522): the node is the graph's, which the build
				// looks up once the graph is described.
				source.controlRoom = true;
				source.deviceInput = true;
				source.source = channel.id;              // per track: two tracks on one channel record it twice
				channels = channelCount(channel.format); // its input node has the track's format
			}
			else if (channel.input >= 0 || channel.inputMix.kind == RenderTarget::Kind::Bus)
			{
				// Input and output busses are recorded after their sections and faders.
				source.node = channel.input >= 0 ? channel.input : channel.inputMix.index;
				const RenderBus& bus = snapshot.busses[static_cast<size_t>(source.node)];
				source.source = bus.id;
				channels = channelCount(bus.format);
			}
			else
			{
				// The node of the channel it records, after its fader: its panner's output if that is wider.
				const RenderChannel& played = snapshot.channels[static_cast<size_t>(channel.inputMix.index)];
				source.node = static_cast<int>(snapshot.busses.size() + static_cast<size_t>(channel.inputMix.index));
				source.source = played.id;
				channels =
					played.panned == ChannelFormat::None ? channelCount(played.format) : channelCount(played.panned);
			}
			const auto shared = std::find_if(sources.begin(), sources.end(),
				[&source](const RecordSource& previous) { return previous.source == source.source; });
			if (shared != sources.end())
			{
				source.base = shared->base;
				source.channels = shared->channels;
				sources.push_back(source);
				continue;
			}
			// The first graph channels free in a row for all of its channels.
			int base = 0;
			for (int free = 0; free < channels && base + channels <= g_graphChannels;)
				if (taken.test(static_cast<size_t>(base) + static_cast<size_t>(free)))
				{
					base += free + 1;
					free = 0;
				}
				else
				{
					++free;
				}
			if (channels == 0 || base + channels > g_graphChannels)
				continue; // updateRecorder falls back to device input; other sources record nothing
			source.base = base;
			source.channels = channels;
			take(source);
			sources.push_back(source);
		}
		return sources;
	}

	AutoMonitoring AudioEngine::autoMonitoring() const
	{
		return autoMonitoringFromName(m_settings.get(settings::g_audioAutoMonitoring));
	}

	bool AudioEngine::constrainLatency() const
	{
		return m_settings.get(settings::g_audioConstrainLatency);
	}

	uint32_t AudioEngine::constrainThreshold() const
	{
		// The user setting is in milliseconds; the graph compares samples at the device's rate.
		const double rate = m_device ? m_device->format().sampleRate : m_snapshots.latest().sampleRate;
		const double ms = std::max(0.0, m_settings.get(settings::g_audioConstrainLatencyThreshold));
		return static_cast<uint32_t>(std::lround(ms * rate / 1000.0));
	}

	MeterPosition AudioEngine::meterPosition() const
	{
		const std::string position = m_settings.get(settings::g_meterPosition);
		if (position == "input")
			return MeterPosition::Input;
		return position == "postFader" ? MeterPosition::PostFader : MeterPosition::PostPanner;
	}

	bool AudioEngine::eqQuick() const
	{
		return m_settings.get(settings::g_audioEqTransition) == "quick";
	}

	AudioEngine::ListenGains AudioEngine::listenGains() const
	{
		return {static_cast<float>(volumeGain(m_settings.get(settings::g_audioListenDim))),
			static_cast<float>(volumeGain(m_settings.get(settings::g_audioListenLevel)))};
	}

	std::map<std::string, std::string> AudioEngine::deviceOutputs() const
	{
		return midi::deviceOutputs(m_settings.value("midi.devices"));
	}

	void AudioEngine::rebuild(bool takeOverDelayLines)
	{
		m_graphBuilds.fetch_add(1, std::memory_order_relaxed);
		const RenderSnapshot& snapshot = m_snapshots.latest();
		m_autoMonitoring = autoMonitoring();
		m_listenGains = listenGains();
		m_deviceOutputs = deviceOutputs();
		m_externalEffects = m_settings.value("audio.externalEffects");
		m_externalInstruments = m_settings.value("audio.externalInstruments");
		m_externalRoundTrip = deviceRoundTrip();
		m_mutePreSends = m_settings.get(settings::g_audioMutePreSends);
		m_meterPosition = meterPosition();
		m_eqQuick = eqQuick();
		m_treatMutedAudioLikeDeleted = m_settings.get(settings::g_editingTreatMutedAudioLikeDeleted);
		m_thruFilter = thruFilter();
		m_recordEnableThru = m_settings.get(settings::g_midiRecordEnableThru);
		m_constrainLatency = constrainLatency();
		m_constrainThreshold = constrainThreshold();
		const audio::DeviceFormat& format = m_device->format();
		const std::set<ObjectId> queued = queuedChains();
		// Instrument tracks run ahead too: with prefetching on, their source node is kept apart from the fader so
		// that the instrument and its pre-fader inserts can be processed ahead of the device (#3209).
		std::set<ObjectId> sources = queued;
		if (prefetchLevel().has_value())
			for (const RenderChannel& channel : snapshot.channels)
				if (channel.type == TrackType::Instrument)
					sources.insert(channel.id);
		// Channels that stopped listening stay on the listen bus until their listen node glided them out.
		std::vector<ObjectId> fading;
		for (const RenderChannel& channel : snapshot.channels)
			if (const auto state = m_channelStates.find(channel.id); !channel.listen &&
				state != m_channelStates.end() && state->second->listenGain.load(std::memory_order_relaxed) > 0.0f)
				fading.push_back(channel.id);
		// Sends that left a destination glide out of it, unless one of their nodes would close a loop now: then none
		// of them does, they all stop at once.
		std::vector<GoingSend> going = goingSends(snapshot);
		std::vector<graph::FadingSend> fadingSends;
		fadingSends.reserve(going.size());
		for (const GoingSend& send : going)
			fadingSends.push_back(send.node);
		// With listenMode pfl, the listen nodes read their channel's pre-fader tap instead of its output.
		const bool listenPreFader = m_controlRoom.listenPreFader();
		graph::GraphDesc desc = graph::describe(snapshot, fading, fadingSends, listenPreFader, sources);
		if (!going.empty())
			try
			{
				graph::processingOrder(desc);
			}
			catch (const std::invalid_argument&)
			{
				going.clear();
				desc = graph::describe(snapshot, fading, {}, listenPreFader, sources);
			}
		m_sourceNodes.clear();
		m_busFaderNodes.clear();
		std::map<ObjectId, size_t> clipPlayers;
		for (size_t n = 0; n < desc.nodes.size(); ++n)
		{
			const graph::NodeDesc& node = desc.nodes[n];
			if (node.kind == graph::NodeKind::ChannelSource || node.kind == graph::NodeKind::BusSource)
				m_sourceNodes[node.object] = static_cast<int>(n);
			else if (node.kind == graph::NodeKind::Channel || node.kind == graph::NodeKind::VcaMeter)
				m_sourceNodes.emplace(node.object, static_cast<int>(n)); // unless it has a source node
			else if (node.kind == graph::NodeKind::BusFader)
				m_busFaderNodes[node.object] = static_cast<int>(n);
			else if (node.kind == graph::NodeKind::ClipPlayer)
				clipPlayers[node.object] = n;
		}

		// Audio tracks play their playlists.
		std::vector<Playback::Track> tracks;
		std::map<ObjectId, std::string> paths;
		std::map<ObjectId, Playback::Warp> warps;
		for (const RenderMedia& media : snapshot.media)
		{
			paths[media.id] = media.path;
			if (!media.warp.empty())
				warps[media.id] = {media.warp, media.algorithm, media.pitch, media.formants, media.gains};
		}
		m_mediaPaths = paths;
		m_auditionTracks.clear();
		for (const RenderChannel& channel : snapshot.channels)
		{
			if (channel.type != TrackType::Audio)
				continue;
			auto playlist =
				std::make_shared<const Playlist>(makePlaylist(snapshot, channel, m_treatMutedAudioLikeDeleted));
			const auto player = clipPlayers.find(channel.id);
			const int source = player != clipPlayers.end() ? static_cast<int>(player->second) : sourceNode(channel.id);
			if (source >= 0)
				desc.nodes[static_cast<size_t>(source)].processor =
					std::make_shared<TrackPlayer>(playlist, channel.id, m_playback);
			// Auditioning and scrubbing play the events where they are, without the track's delay (#2930).
			m_auditionTracks[channel.track] = {channel.id, playlist};
			if (channel.delay != 0)
			{
				RenderChannel placed;
				placed.autoFades = channel.autoFades;
				placed.audioEvents = channel.audioEvents;
				moveAudio(placed.audioEvents, -channel.delay);
				m_auditionTracks[channel.track].playlist =
					std::make_shared<const Playlist>(makePlaylist(snapshot, placed, m_treatMutedAudioLikeDeleted));
			}
			tracks.push_back({channel.id, std::move(playlist)});
		}
		m_playback.setTracks(std::move(tracks), std::move(paths), snapshot.sampleRate, std::move(warps));
		// For tests (renderAcrossNextGraph). built goes first, so that the block also ends when the build throws.
		std::future<void> inFlight;
		std::promise<void> built;
		if (const uint64_t frames = std::exchange(m_acrossFrames, 0);
			frames != 0 && m_programs && m_dummy != nullptr && !m_dummy->running())
		{
			const auto taken = std::make_shared<std::promise<void>>();
			const std::future<void> took = taken->get_future();
			// Only the first block holds, so that one after a build that threw goes on.
			m_programTaken = [taken, done = built.get_future().share(), held = false]() mutable
			{
				if (std::exchange(held, true))
					return;
				taken->set_value();
				done.wait();
			};
			inFlight = std::async(std::launch::async, [this, frames] { m_dummy->render(*this, frames); });
			took.wait();
		}
		// Read once: a block that takes a graph after this takes the newest one or a later one.
		const uint64_t newest = m_programs ? m_programs->latest().generation : 0;
		const Program* playing = m_programs ? m_programs->used() : nullptr;
		m_blocks = {playing != nullptr ? playing->generation : newest, newest};
		const uint64_t generation = ++m_generation;
		attachSlots(snapshot, desc);
		std::vector<ExternalEffect*> external = externalSlots(desc); // before attachStrips wraps the slots
		attachMidi(snapshot, desc, generation);
		std::vector<ExternalInstrument*> externalInstruments = externalInstrumentSlots();
		attachStrips(snapshot, desc, going);
		std::vector<std::vector<int>> ports = devicePorts(snapshot.busses, m_inputPorts, m_outputPorts);
		if (m_directMonitoring)
			monitorDirectly(snapshot, desc, ports);
		const int clickBus = attachMetronome(snapshot, desc, generation);
		std::vector<std::vector<BusLink>> hardware(snapshot.busses.size());
		for (size_t b = 0; b < snapshot.busses.size(); ++b)
		{
			const RenderBus& bus = snapshot.busses[b];
			if (bus.direction != BusDirection::Output || bus.parent >= 0 || bus.parentChannel != 0)
				continue;
			// While lanes play its direct routing switches (reference manual p. 493), every configured slot has a node
			// that its switch opens and closes, without a new graph.
			std::shared_ptr<PreFaderTap> switches;
			if (automatesDirectRoutes(bus.automation))
			{
				// The node that plays the bus's automation: with plugin slots its source node.
				const auto source =
					std::find_if(desc.nodes.begin(), desc.nodes.end(), [&bus](const graph::NodeDesc& node)
						{ return node.kind == graph::NodeKind::BusSource && node.object == bus.id; });
				const graph::NodeDesc& first = source != desc.nodes.end() ? *source : desc.nodes[b];
				if (auto* strip = dynamic_cast<BusStrip*>(first.processor.get()))
					switches = strip->tapSwitches();
			}
			for (size_t slot = 0; slot < g_maxDirectRoutes; ++slot)
			{
				if (!switches && (bus.directRouting.actives & (1u << slot)) == 0)
					continue;
				if (slot == 0 && !switches)
				{
					hardware[b].push_back({static_cast<int>(b), ports[b], bus.mainMix, {}, nullptr, 0});
					continue;
				}
				const HardwareRoute* route = slot == 0 ? nullptr : &bus.directRouting.destinations[slot - 1];
				if (route != nullptr && route->ports.empty())
					continue;
				graph::NodeDesc node;
				node.kind = graph::NodeKind::Builtin;
				node.format = route != nullptr ? route->format : bus.format;
				if (switches)
					node.processor = std::make_shared<DirectRouteSwitch>(switches, slot);
				const int index = static_cast<int>(desc.nodes.size());
				desc.nodes.push_back(std::move(node));
				desc.audio.push_back({static_cast<int>(b), index});
				BusLink link{index, {}, bus.mainMix, {}, switches, static_cast<int>(g_directRouteControls + slot)};
				if (route == nullptr)
					link.ports = ports[b];
				else
					for (const std::string& name : route->ports)
					{
						const auto found = std::find(m_outputPorts.begin(), m_outputPorts.end(), name);
						link.ports.push_back(
							found == m_outputPorts.end() ? -1 : static_cast<int>(found - m_outputPorts.begin()));
					}
				hardware[b].push_back(std::move(link));
			}
		}
		attachPrefetch(snapshot, desc, queued);

		// The graph this one replaces keeps playing until the swap; the new one takes over its delay lines (#2510).
		// A render from a point starts from silence instead: its lines must not begin with what played last.
		const graph::CompiledGraph* previous = takeOverDelayLines && m_programs ? &m_programs->latest().graph : nullptr;
		auto program = std::make_unique<Program>(desc, format.sampleRate, format.blockSize, previous);
		for (const graph::PrefetchChainDesc& chain : desc.chains)
			if (chain.ahead)
				program->aheadChannels.insert(chain.channel);
		program->externalSlots = std::move(external);
		program->externalInstruments = std::move(externalInstruments);
		delayAutomation(snapshot, desc, *program);
		program->tempo = snapshot.tempo;
		program->signatures = snapshot.signatures;
		program->arranger = snapshot.arranger;
		rotatePlans(
			snapshot.arranger); // the cue thread walks the plan the transport's state means, not just the new one
		program->sampleRate = snapshot.sampleRate;
		program->frameRate = snapshot.frameRate;
		program->startTime = snapshot.startTime;
		program->generation = generation;
		program->releases = releases(program->graph);
		// What the graph feeds the tracks that record a channel or an output bus, per graph channel of the recorder's
		// chunks (updateRecorder reads the same list for the tracks' ports).
		m_recordSourcesHeld = recordsAudio();
		m_recordSources = recordSources(snapshot);
		for (const RecordSource& source : m_recordSources)
			for (int c = 0; c < source.channels; ++c)
			{
				const size_t slot = static_cast<size_t>(source.base) + static_cast<size_t>(c);
				if (program->recordSources.size() <= slot)
					program->recordSources.resize(slot + 1);
				program->recordInputs.set(slot, source.deviceInput);
				program->recordSources[slot] = {
					source.controlRoom ? roomInputNode(desc, source.channel) : source.node, c};
				program->recordLatencies[slot] =
					m_adjustRecordLatency && source.node >= 0 ? program->graph.pathLatency(source.node) : 0;
			}
		if (m_adjustRecordLatency)
			for (const RenderChannel& channel : snapshot.channels)
				if (channel.type == TrackType::Audio && channel.input >= 0)
					program->recordInputDelay =
						std::max(program->recordInputDelay, program->graph.pathLatency(channel.input));
		program->sequencers.assign(m_sequencers.begin(), m_sequencers.end()); // ordered by channel id
		for (const auto& entry : program->sequencers)
			program->midiStates.push_back(m_channelStates.at(entry.first));
		for (const auto& entry : m_stripSends)
			program->midiStates.push_back(entry.second.state);
		for (const auto& [channel, instrument] : m_instruments)
		{
			program->instruments.emplace_back(channel, instrument.channel);
			for (const auto& entry : instrument.sends)
				program->midiSendTaps.push_back(entry.second);
			for (const auto& entry : instrument.soundTaps)
				program->soundTaps.push_back(entry.second);
		}
		attachPorts(snapshot, *program, generation);
		for (const auto& [channel, sequencer] : program->sequencers)
		{
			uint64_t destination = 0; // its own instrument, or the one it is routed to
			for (const auto& [id, instrument] : m_instruments)
				if (id == channel || instrument.sources.count(channel) != 0)
					destination = instrument.channel->serial();
			program->destinations.push_back(destination);
			const auto found = std::find_if(snapshot.channels.begin(), snapshot.channels.end(),
				[channel = channel](const RenderChannel& candidate) { return candidate.id == channel; });
			uint8_t thru = found != snapshot.channels.end() && found->midiThru ? 1 : 0;
			if (found != snapshot.channels.end() && found->midiPort != 0)
			{
				// ponytail: up to PortInputs::g_max ports; tracks of more play nothing.
				std::array<uint64_t, PortInputs::g_max>& single = program->ports;
				auto port =
					static_cast<size_t>(std::find(single.begin(), single.end(), found->midiPort) - single.begin());
				if (port == single.size())
					port = static_cast<size_t>(std::find(single.begin(), single.end(), 0) - single.begin());
				if (port < single.size())
				{
					single.at(port) = found->midiPort;
					thru = static_cast<uint8_t>(2 + port);
				}
			}
			program->thru.push_back(thru);
			// With Chord Pad Output Mode on the pads play into the tracks of all MIDI inputs too, each its player's
			// notes: those of the player whose track it is, or the selected player's (#1089).
			const bool pads = found != snapshot.channels.end() &&
				(found->padThru || (snapshot.chordPadKeys.output && found->midiThru));
			const int player = pads && found->padPlayer >= 0 ? found->padPlayer : snapshot.chordPadKeys.selected;
			for (size_t i = 0; i < program->padThru.size(); ++i)
				program->padThru.at(i).push_back(static_cast<uint8_t>(pads && static_cast<int>(i) == player));
			Program::ControllerInput controllerInput;
			if (found != snapshot.channels.end())
			{
				controllerInput.track = found->track;
				controllerInput.controllers = found->controllersToAutomation;
				controllerInput.latencyCompensation = found->latencyCompensation;
			}
			program->controllerInput.push_back(controllerInput);
		}
		// What the audio thread may read after the graph: tracks that run ahead have their sequencers and instruments
		// on the prefetch threads, and never record input; their played events come with the audio for midi.capture.
		for (const auto& entry : program->sequencers)
			if (program->aheadChannels.count(entry.first) == 0)
				program->recordingSequencers.push_back(entry);
		for (const auto& [channel, instrument] : program->instruments)
		{
			const graph::EventBuffer* played = &instrument->played();
			for (const graph::PrefetchChainDesc& chain : desc.chains)
				if (chain.channel == channel && chain.instrumentPlayed != nullptr)
				{
					played = chain.instrumentPlayed.get();
					break;
				}
			program->capturedInstruments.emplace_back(channel, played);
		}
		program->chordPadKeys = snapshot.chordPadKeys;
		// The control room's monitors and phones have their ports to themselves, and it plays the cue mixes itself.
		// clickBus is this graph's, which the audio thread reads while this program plays; m_clickNode may already
		// name a later one's node.
		program->controlRoom = m_controlRoom.routing(snapshot, desc.centerGain, snapshot.panLaw, m_inputPorts,
			m_outputPorts, format.blockSize, clickBus, format.sampleRate);
		if (program->controlRoom)
		{
			program->metersMix = program->controlRoom->monitoring;
			for (size_t b = 0; b < snapshot.busses.size(); ++b)
				for (BusLink& link : hardware[b])
					for (int& port : link.ports)
						if (port >= 0 &&
							(snapshot.busses[b].cue || program->controlRoom->taken[static_cast<size_t>(port)]))
						{
							port = -1;
							// meterMainMix's: mainPorts below, or any that a lane switches on
							if (snapshot.busses[b].mainMix && (link.switches || &link == hardware[b].data()))
								program->metersMix = true;
						}
		}
		// Bus nodes come first, in bus order (graph::describe); child busses reach the device through their parent.
		for (size_t b = 0; b < snapshot.busses.size(); ++b)
			if (snapshot.busses[b].mainMix)
			{
				program->mainNode = static_cast<int>(b);
				if (!hardware[b].empty())
					program->mainPorts = hardware[b].front().ports;
				const int channels = channelCount(snapshot.busses[b].format);
				program->monitorBuffer.resize(static_cast<size_t>(channels) * format.blockSize);
				program->auditionBuffer.resize(static_cast<size_t>(channels) * format.blockSize);
				for (int c = 0; c < channels; ++c)
				{
					program->monitorAudio.push_back(
						program->monitorBuffer.data() + (static_cast<size_t>(c) * format.blockSize));
					program->auditionAudio.push_back(
						program->auditionBuffer.data() + (static_cast<size_t>(c) * format.blockSize));
					program->monitorPorts.push_back(c);
				}
				for (BusLink& link : hardware[b])
					link.monitorGains = conversionGains(snapshot.busses[b].format,
						desc.nodes.at(static_cast<size_t>(link.node)).format, desc.centerGain);
				program->stereoMain = playsTestSignal(snapshot.busses[b]);
			}
		for (size_t b = 0; b < snapshot.busses.size(); ++b)
		{
			if (snapshot.busses[b].parent >= 0 || snapshot.busses[b].parentChannel != 0)
				continue;
			if (snapshot.busses[b].mainMix)
				program->mainOutput = static_cast<int>(program->outputs.size());
			if (snapshot.busses[b].direction == BusDirection::Input)
			{
				// An input bus with inserts takes its device input at its first node, before the slots; without
				// them its node is the first.
				int node = static_cast<int>(b);
				if (!snapshot.busses[b].slots.empty())
					for (size_t n = 0; n < desc.nodes.size(); ++n)
						if (desc.nodes[n].kind == graph::NodeKind::BusSource &&
							desc.nodes[n].object == snapshot.busses[b].id)
						{
							node = static_cast<int>(n);
							break;
						}
				program->inputs.push_back({node, std::move(ports[b]), false, {}, nullptr, 0});
			}
			else
			{
				for (BusLink& link : hardware[b])
					program->outputs.push_back(std::move(link));
			}
		}
		// A track that records an external input of the control room or its talkback reads that channel's device
		// ports at its own input node, with the channel's input gain and phase (reference manual p. 522).
		for (const RenderChannel& channel : snapshot.channels)
		{
			if (channel.controlRoomInput.kind == ControlRoomInput::Kind::None)
				continue;
			const int node = roomInputNode(desc, channel.id);
			if (node < 0)
				continue;
			RoomInput link;
			link.node = node;
			link.channel = channel.controlRoomInput;
			ChannelFormat roomFormat = ChannelFormat::None;
			m_controlRoom.input(channel.controlRoomInput, m_inputPorts, roomFormat, link.ports);
			link.gain = m_controlRoom.inputControl(channel.controlRoomInput);
			program->roomInputs.push_back(std::move(link));
		}
		for (size_t n = 0; n < desc.nodes.size(); ++n)
			if (desc.nodes[n].kind == graph::NodeKind::ListenBus)
				program->listenNode = static_cast<int>(n);
		program->listening = program->listenNode >= 0 &&
			std::any_of(snapshot.channels.begin(), snapshot.channels.end(),
				[](const RenderChannel& channel) { return channel.listen && channel.format != ChannelFormat::None; });
		program->listen = m_listenGains;
		// The main mix is late by its longest path; recordings adjust for that latency (#71) while the option is on.
		uint32_t recordLatency = 0;
		bool hasMain = false;
		for (size_t b = 0; b < snapshot.busses.size(); ++b)
			if (snapshot.busses[b].mainMix)
			{
				recordLatency = program->graph.pathLatency(static_cast<int>(b));
				hasMain = true;
				break;
			}
		if (!hasMain)
			for (size_t b = 0; b < snapshot.busses.size(); ++b)
				if (snapshot.busses[b].direction == BusDirection::Output)
					recordLatency = std::max(recordLatency, program->graph.pathLatency(static_cast<int>(b)));
		m_recordLatency = recordLatency;
		m_recordOffset.store(recordOffset(), std::memory_order_relaxed);
		if (m_device != nullptr)
			m_midiLatency.store(std::clamp<int64_t>(static_cast<int64_t>(m_device->latency().output) + recordLatency, 0,
									g_maxRecordOffset),
				std::memory_order_relaxed);
		m_revision = snapshot.revision;
		if (!m_restoredTransport) // another project places the transport itself, after this
			retimeTransport(generation);
		if (m_programs)
			m_programs->publish(std::move(program));
		else
			m_programs = std::make_unique<rt::SnapshotPublisher<Program>>(std::move(program));
		if (m_slots)
			m_slots->retire(generation);
		if (inFlight.valid())
		{
			built.set_value();
			inFlight.get();
			m_programTaken = nullptr;
		}
	}

	std::string AudioEngine::midiOutputPort(const RenderChannel& channel) const
	{
		if (channel.type == TrackType::Instrument)
		{
			const std::optional<std::string> name = externalInstrumentName(channel.instrument);
			if (!name)
				return {};
			const auto instrument = m_externalInstruments.find(*name);
			if (instrument == m_externalInstruments.end())
				return {};
			const std::string port = instrument->value("midiDevice", std::string());
			if (port.empty())
				return {};
			const auto output = m_deviceOutputs.find(port);
			return output == m_deviceOutputs.end() ? std::string() : output->second;
		}
		const auto device = m_deviceOutputs.find(channel.device);
		if (!channel.midiOutputPort.empty() || channel.type != TrackType::Midi ||
			channel.output.kind != RenderTarget::Kind::None || device == m_deviceOutputs.end())
			return channel.midiOutputPort;
		return device->second;
	}

	uint32_t AudioEngine::soundOutputId(const std::string& output)
	{
		if (isPortSoundOutput(output))
			return static_cast<uint32_t>(m_midi.outputSlot(output) + 1);
		const auto [found, inserted] =
			m_soundOutputIds.try_emplace(output, static_cast<uint32_t>(m_soundOutputIds.size()) + 1);
		(void)inserted;
		return g_instrumentOutputBase + found->second;
	}

	void AudioEngine::attachPorts(const RenderSnapshot& snapshot, Program& program, uint64_t generation)
	{
		// A channel that comes back to its port before its release ran keeps its notes there.
		std::map<std::tuple<ObjectId, size_t, int>, std::shared_ptr<MidiPorts::HeldNotes>> kept;
		std::vector<ObjectId> sources; // of program.midiOutputs
		// What plays to a port: a channel, some of its drum sounds, or the MIDI click as channel 0 after them, with
		// its node and the port's key.
		const auto attach = [&](ObjectId source, int node, const std::string& port,
								const std::shared_ptr<const SoundPortEvents>& sounds, uint32_t output, size_t send = 0)
		{
			if (port.empty())
				return;
			sources.push_back(source);
			const int slot = m_midi.outputSlot(port);
			const std::tuple<ObjectId, size_t, int> key{source, send, slot};
			// Drum sounds on the port of the channel's MIDI device share the channel's notes there.
			if (const auto shared = kept.find(key); shared != kept.end())
			{
				program.midiOutputs.push_back(
					{node, slot, shared->second, sounds, output, send != 0 || source == 0, m_midi.mpeOutput(slot)});
				return;
			}
			std::shared_ptr<MidiPorts::HeldNotes> held;
			if (const auto found = m_portNotes.find(key); found != m_portNotes.end())
				held = std::move(found->second);
			const auto pending = std::find_if(m_portReleases.begin(), m_portReleases.end(),
				[&key](const PendingPortRelease& release) { return release.channelAndSlot == key; });
			if (pending != m_portReleases.end())
			{
				held = std::move(pending->held);
				m_portReleases.erase(pending);
			}
			if (!held)
				held = std::make_shared<MidiPorts::HeldNotes>();
			program.midiOutputs.push_back(
				{node, slot, held, sounds, output, send != 0 || source == 0, m_midi.mpeOutput(slot)});
			kept.emplace(key, std::move(held));
		};
		for (const RenderChannel& channel : snapshot.channels)
		{
			const int sourceNodeIndex = sourceNode(channel.id);
			const int node = sourceNodeIndex >= 0 ? sourceNodeIndex : program.graph.find(channel.id);
			const std::string own = midiOutputPort(channel);
			attach(channel.id, node, own, nullptr, {});
			if (const auto sounds = m_soundPorts.find(channel.id); sounds != m_soundPorts.end())
				for (const std::string& output : channel.soundOutputs)
					if (isPortSoundOutput(output))
						attach(channel.id, node, output, sounds->second, soundOutputId(output));
			for (size_t s = 0; s < channel.midiSends.slots.size(); ++s)
			{
				const midi::EffectSlot& send = channel.midiSends.slots[s];
				const auto found = m_stripSends.find({channel.id, s});
				if (!channel.midiSends.bypass && send.on && !send.effect.empty() && send.port != own &&
					found != m_stripSends.end())
					attach(channel.id, found->second.node, send.port, nullptr, {}, s + 1);
			}
		}
		if (clickSettings(snapshot).midi && m_clickNode >= 0)
			attach(0, m_clickNode, clickSettings(snapshot).port, nullptr, {});
		for (int slot = 0; slot < m_midi.outputSlots(); ++slot)
		{
			std::shared_ptr<ControlReset>& reset = m_portControls[slot];
			if (!reset)
				reset = std::make_shared<ControlReset>();
			program.portControls.push_back({slot, reset, {}, m_midi.mpeOutput(slot),
				std::make_shared<std::vector<midi::MpeOutput::Source>>(), {}});
		}
		for (size_t i = 0; i < program.midiOutputs.size(); ++i)
		{
			PortControls& port = program.portControls.at(static_cast<size_t>(program.midiOutputs[i].slot));
			port.outputs.push_back(i);
			port.mpeSources->reserve(port.outputs.size() + 1); // and the resets
			if (const auto source = m_sequencers.find(sources[i]); source != m_sequencers.end())
				port.sources.push_back(source->second);
		}
		for (auto& [key, held] : m_portNotes)
			if (held)
				m_portReleases.push_back({key, std::move(held), generation});
		m_portNotes = std::move(kept);
		// Until the audio thread started a program that has them, as it may skip programs.
		const uint64_t started = m_started.load(std::memory_order_acquire);
		m_portReleases.erase(
			std::remove_if(m_portReleases.begin(), m_portReleases.end(),
				[started](const PendingPortRelease& release) { return release.generation <= started; }),
			m_portReleases.end());
		for (const PendingPortRelease& release : m_portReleases)
		{
			const int slot = std::get<2>(release.channelAndSlot);
			program.portReleases.push_back({-1, slot, release.held, nullptr, {}, false, m_midi.mpeOutput(slot)});
		}
	}

	int AudioEngine::sourceNode(ObjectId channel) const
	{
		const auto found = m_sourceNodes.find(channel);
		return found != m_sourceNodes.end() ? found->second : -1;
	}

	void AudioEngine::announceSlots(CommandContext* context)
	{
		const auto announce = [this, context](Json data)
		{
			if (context != nullptr)
				context->emit("plugin.changed", std::move(data));
			else if (m_engine != nullptr)
				m_engine->broadcast("plugin.changed", std::move(data));
		};
		// A new slot's command reported it loading, or noDevice without a device. Every command that opens or closes
		// the device announces, so the device the slots were announced with last is the one the command saw.
		const std::string reported = m_slotsHadDevice ? "loading" : "noDevice";
		std::map<ObjectId, std::string> statuses;
		forEachSlot(m_snapshots.latest(),
			[&](ObjectId /*owner*/, const RenderSlot& slot)
			{
				std::string status = slotStatus(slot.id);
				const auto announced = m_slotStatuses.find(slot.id);
				if (status != (announced != m_slotStatuses.end() ? announced->second : reported) && m_describeSlot)
				{
					Json described = m_describeSlot(slot.id);
					if (!described.is_null())
						announce({{"slot", std::move(described)}});
				}
				statuses[slot.id] = std::move(status);
			});
		m_slotStatuses = std::move(statuses);
		m_slotsHadDevice = m_device != nullptr;
		announceSideChainInputs(context);
		announceProblems(context);
	}

	void AudioEngine::announceSideChainInputs(CommandContext* context)
	{
		std::map<ObjectId, std::vector<std::string>> inputs;
		const auto add = [&](ObjectId slot)
		{
			const std::vector<plugin::AudioPortInfo> ports = slotSideChainInputs(slot);
			if (ports.size() > 1)
				for (const plugin::AudioPortInfo& port : ports)
					inputs[slot].push_back(port.name);
		};
		const RenderSnapshot& snapshot = m_snapshots.latest();
		forEachSlot(snapshot, [&](ObjectId /*owner*/, const RenderSlot& slot) { add(slot.id); });
		for (const RenderChannel& channel : snapshot.channels)
			if (channel.instrumentSlot)
				add(channel.instrumentSlot->id);
		if (inputs == m_sideChainInputs)
			return;
		m_sideChainInputs = std::move(inputs);
		if (context != nullptr)
			context->emit("plugin.sideChainInputsChanged", Json::object());
		else if (m_engine != nullptr)
			m_engine->broadcast("plugin.sideChainInputsChanged", Json::object());
	}

	Json AudioEngine::pluginProblems()
	{
		bool settled = true;
		Json plugins = Json::array();
		if (m_slots && m_engine != nullptr)
		{
			const bool safeMode = m_engine->pluginHosts().deactivated();
			const auto check = [&](const RenderSlot& slot)
			{
				const std::string status = slotStatus(slot.id);
				settled = settled && status != "loading" && status != "noDevice";
				if (status != "failed" && status != "unavailable")
					return;
				const plugins::SlotInstances::Problem problem = m_slots->problem(slot.id);
				std::string reason = "failed";
				if (externalEffectName(slot.plugin))
					reason = "externalEffect";
				else if (externalInstrumentName(slot.plugin))
					reason = "externalInstrument";
				else if (safeMode && slot.plugin.rfind("builtin:", 0) != 0)
					reason = "safeMode";
				else if (problem.unknown || status == "unavailable")
					reason = "missing";
				plugins.push_back({{"slot", slot.id}, {"plugin", slot.plugin}, {"status", status}, {"reason", reason},
					{"error", reason == "failed" ? problem.error : std::string()}});
			};
			for (const RenderChannel& channel : m_snapshots.latest().channels)
			{
				if (channel.instrumentSlot)
					check(*channel.instrumentSlot);
				for (const RenderSlot& slot : channel.slots)
					check(slot);
			}
			for (const RenderBus& bus : m_snapshots.latest().busses)
				for (const RenderSlot& slot : bus.slots)
					check(slot);
		}
		m_problemsSettled = m_problemsSettled && settled;
		return {{"settled", settled}, {"plugins", std::move(plugins)}};
	}

	void AudioEngine::announceProblems(CommandContext* context)
	{
		Json problems = pluginProblems();
		const bool settled = problems.at("settled").get<bool>();
		if (settled == m_problemsSettled && problems.at("plugins") == m_problems)
			return;
		m_problemsSettled = settled;
		m_problems = std::move(problems.at("plugins"));
		if (context != nullptr)
			context->emit("plugin.problemsChanged", {{"settled", settled}});
		else if (m_engine != nullptr)
			m_engine->broadcast("plugin.problemsChanged", {{"settled", settled}});
	}

	AudioEngine::PluginPresetList AudioEngine::pluginPresets(const std::string& plugin)
	{
		const std::optional<plugins::FileStamp> stamp =
			m_engine != nullptr ? m_engine->pluginManager().stamp(plugin) : std::nullopt;
		const PluginPresetKey key{plugin, stamp ? stamp->modified : 0, stamp ? stamp->size : 0};
		const auto found = m_pluginPresets.find(key);
		if (found != m_pluginPresets.end())
			return {found->second.presets, !found->second.ready};
		PluginPresetEntry& entry = m_pluginPresets[key];
		if (m_engine == nullptr)
		{
			entry.ready = true;
			return {{}, false};
		}
		startPresetDiscovery(key);
		return {{}, true};
	}

	void AudioEngine::startPresetDiscovery(const PluginPresetKey& key)
	{
		m_engine->startJob("plugin.presets",
			[this, key](JobContext& job)
			{
				std::vector<plugin::PresetInfo> presets;
				try
				{
					if (m_slots)
						presets = m_slots->discoverPresets(key.plugin).get();
				}
				catch (const std::exception& error)
				{
					logging::warning("Plugin presets: discovering {} failed: {}", key.plugin, error.what());
				}
				Json list = Json::array();
				for (const plugin::PresetInfo& preset : presets)
					list.push_back({{"name", preset.name}, {"location", preset.location}, {"key", preset.key},
						{"category", preset.category}, {"flags", preset.flags}});
				return job.command("plugin.finishPresetDiscovery",
					{{"plugin", key.plugin}, {"modified", key.modified}, {"size", key.size},
						{"presets", std::move(list)}});
			});
	}

	plugins::SlotInstances::PendingLoad AudioEngine::loadSlot(
		ObjectId slot, std::function<bool(plugins::PluginSlot&)> action)
	{
		if (!m_slots)
		{
			std::promise<plugins::SlotInstances::PresetResult> promise;
			std::future<plugins::SlotInstances::PresetResult> result = promise.get_future();
			promise.set_value({});
			return {0, std::move(result), {}};
		}
		return m_slots->load(slot, std::move(action));
	}

	plugins::SlotInstances::PendingSave AudioEngine::saveSlotState(
		ObjectId slot, plugin::StateContext context, const std::map<uint32_t, double>& own)
	{
		if (!m_slots)
		{
			std::promise<plugins::SlotInstances::StateResult> promise;
			std::future<plugins::SlotInstances::StateResult> result = promise.get_future();
			promise.set_value({});
			return {0, std::move(result)};
		}
		return m_slots->saveState(slot, context, own);
	}

	plugins::SlotInstances::PendingStates AudioEngine::saveSlotStates(
		const std::optional<std::vector<ObjectId>>& slots) const
	{
		return m_slots ? m_slots->saveStates(slots) : plugins::SlotInstances::PendingStates{};
	}

	plugins::SlotInstances::PendingEditor AudioEngine::openSlotEditor(
		ObjectId slot, bool floating, double scale, bool allowWindowResize)
	{
		if (!m_slots)
		{
			std::promise<plugins::SlotInstances::EditorResult> promise;
			std::future<plugins::SlotInstances::EditorResult> result = promise.get_future();
			plugins::SlotInstances::EditorResult failed;
			failed.error = "the audio engine is not ready";
			promise.set_value(std::move(failed));
			return {0, std::move(result)};
		}
		return m_slots->openEditor(slot, floating, scale, std::nullopt, allowWindowResize);
	}

	void AudioEngine::setSlotEditorScale(const std::string& plugin, double scale)
	{
		if (m_slots)
			m_slots->setEditorScale(plugin, scale);
	}

	plugins::SlotInstances::PendingEditor AudioEngine::closeSlotEditor(ObjectId slot)
	{
		if (!m_slots)
		{
			std::promise<plugins::SlotInstances::EditorResult> promise;
			std::future<plugins::SlotInstances::EditorResult> result = promise.get_future();
			plugins::SlotInstances::EditorResult failed;
			failed.error = "the audio engine is not ready";
			promise.set_value(std::move(failed));
			return {0, std::move(result)};
		}
		return m_slots->closeEditor(slot);
	}

	plugins::SlotInstances::PendingEditor AudioEngine::setSlotEditorShown(ObjectId slot, bool shown)
	{
		if (!m_slots)
		{
			std::promise<plugins::SlotInstances::EditorResult> promise;
			std::future<plugins::SlotInstances::EditorResult> result = promise.get_future();
			plugins::SlotInstances::EditorResult failed;
			failed.error = "the audio engine is not ready";
			promise.set_value(std::move(failed));
			return {0, std::move(result)};
		}
		return m_slots->setEditorShown(slot, shown);
	}

	plugins::SlotInstances::PendingEditor AudioEngine::resizeSlotEditor(ObjectId slot, uint32_t width, uint32_t height)
	{
		if (!m_slots)
		{
			std::promise<plugins::SlotInstances::EditorResult> promise;
			std::future<plugins::SlotInstances::EditorResult> result = promise.get_future();
			plugins::SlotInstances::EditorResult failed;
			failed.error = "the audio engine is not ready";
			promise.set_value(std::move(failed));
			return {0, std::move(result)};
		}
		return m_slots->resizeEditor(slot, width, height);
	}

	std::future<plugins::SlotInstances::EditorCapture> AudioEngine::captureSlotEditor(ObjectId slot) const
	{
		if (m_slots)
			return m_slots->captureEditor(slot);
		std::promise<plugins::SlotInstances::EditorCapture> promise;
		plugins::SlotInstances::EditorCapture failed;
		failed.error = "the audio engine is not ready";
		promise.set_value(std::move(failed));
		return promise.get_future();
	}

	void AudioEngine::resetLatchBuffer(ObjectId channel)
	{
		if (const auto found = m_sequencers.find(channel); found != m_sequencers.end())
			found->second->resetLatchBuffer();
	}

	uint64_t AudioEngine::slotGeneration(ObjectId slot) const
	{
		return m_slots ? m_slots->slotGeneration(slot) : 0;
	}

	std::vector<plugins::SlotInstances::EditorEvent> AudioEngine::takeSlotEditorEvents()
	{
		return m_slots ? m_slots->takeEditorEvents() : std::vector<plugins::SlotInstances::EditorEvent>{};
	}

	void AudioEngine::adoptSlotState(ObjectId slot, std::shared_ptr<const std::vector<uint8_t>> state)
	{
		if (m_slots)
			m_slots->adoptState(slot, std::move(state));
	}

	void AudioEngine::restoreSlotState(ObjectId slot, std::shared_ptr<const std::vector<uint8_t>> before)
	{
		if (m_slots)
			m_slots->restoreState(slot, std::move(before));
	}

	std::string AudioEngine::slotStatus(ObjectId slot) const
	{
		if (!m_device || !m_slots)
			return "noDevice";
		const std::string status = m_slots->status(slot);
		if (status == "failed" && m_engine != nullptr)
		{
			// A scan found the plugin, and audio.updatePlugins makes it, or a scan that runs may still find it.
			const plugins::SlotInstances::Problem problem = m_slots->problem(slot);
			if (problem.found || (problem.unknown && m_engine->pluginManager().scanning()))
				return "loading";
		}
		// Made or activated, but the audio still passes it: audio.updatePlugins, which its job posted, puts it into the
		// graph, or restarts it for what was set since the job began, such as its side-chain input (#3208).
		if (status == "active" && m_slots->processor(slot) == nullptr)
			return "loading";
		return status.empty() ? "loading" : status; // the graph is built again after the command
	}

	plugins::ParameterText AudioEngine::slotParameterValueToText(ObjectId slot, uint32_t parameter, double value) const
	{
		return m_slots ? m_slots->parameterValueToText(slot, parameter, value) : plugins::ParameterText{};
	}

	plugins::ParameterNumber AudioEngine::slotParameterTextToValue(
		ObjectId slot, uint32_t parameter, const std::string& text) const
	{
		return m_slots ? m_slots->parameterTextToValue(slot, parameter, text) : plugins::ParameterNumber{};
	}

	std::vector<plugin::AudioPortInfo> AudioEngine::slotOutputs(ObjectId slot) const
	{
		return m_slots ? m_slots->outputPorts(slot) : std::vector<plugin::AudioPortInfo>{};
	}

	std::vector<plugin::AudioPortInfo> AudioEngine::slotSideChainInputs(ObjectId slot) const
	{
		return m_slots ? m_slots->sideChainInputs(slot) : std::vector<plugin::AudioPortInfo>{};
	}

	std::vector<plugin::RemoteControlsPage> AudioEngine::slotRemoteControls(ObjectId slot) const
	{
		return m_slots ? m_slots->remoteControls(slot) : std::vector<plugin::RemoteControlsPage>{};
	}

	std::vector<plugin::KeySwitch> AudioEngine::slotKeySwitches(ObjectId slot, const std::string& plugin) const
	{
		return m_slots ? m_slots->keySwitches(slot, plugin) : std::vector<plugin::KeySwitch>{};
	}

	std::vector<plugin::NoteExpressionInfo> AudioEngine::slotNoteExpressions(
		ObjectId slot, const std::string& plugin, uint32_t port, uint32_t channel) const
	{
		return m_slots ? m_slots->liveNoteExpressions(slot, plugin, port, channel)
					   : std::vector<plugin::NoteExpressionInfo>{};
	}

	Json AudioEngine::slotLatency(ObjectId slot) const
	{
		// A slot latency constraining turned off adds none: its node passes the audio unchanged.
		const bool off = m_constrainedOff.count(slot) != 0;
		uint32_t latency = 0;
		if (!off && m_device && m_slots)
			if (const std::shared_ptr<plugins::PluginSlot> processor = m_slots->processor(slot))
				latency = processor->latency();
		return {{"latency", latency}, {"lowLatency", m_slots && m_slots->lowLatency(slot)}, {"off", off},
			{"hasLowLatency", m_slots && m_slots->hasLowLatency(slot)}};
	}

	plugins::SlotInstances::RemoteFactory AudioEngine::remoteFactory(bool patient)
	{
		if (m_engine == nullptr)
			return {};
		Engine* engine = m_engine;
		return [engine, patient](const std::string& plugin, plugin::Host& host) -> std::unique_ptr<plugin::Plugin>
		{
			if (const std::optional<plugins::PluginRef> known = engine->pluginManager().ref(plugin))
				return engine->pluginHosts().loadHere(*known, &host, patient);
			try
			{
				// A format that needs no file may still have it.
				return engine->pluginHosts().loadHere({plugin, std::string(), std::string()}, &host, patient);
			}
			catch (const std::exception& error)
			{
				throw plugins::UnknownPlugin(error.what());
			}
		};
	}

	void AudioEngine::pluginsFound()
	{
		if (!m_slots)
			return;
		const bool scanning = m_engine->pluginManager().scanning();
		const bool turned = std::exchange(m_scanningPlugins, scanning) != scanning; // slotStatus has another answer
		if (m_slots->anyFound() || (turned && m_slots->anyUnknown()))
			m_engine->post("audio.updatePlugins");
	}

	void AudioEngine::attachSlots(const RenderSnapshot& snapshot, graph::GraphDesc& desc)
	{
		if (!m_slots)
			return;
		std::vector<plugins::SlotInstances::Wanted> wanted;
		for (const RenderChannel& channel : snapshot.channels)
		{
			if (channel.instrumentSlot)
				wanted.push_back({&*channel.instrumentSlot, static_cast<uint32_t>(channelCount(channel.format)), true,
					nullptr, externalInstrumentSetup(channel.instrumentSlot->plugin)});
			const ChannelFormat output = channelOutputFormat(channel);
			for (const RenderSlot& slot : channel.slots)
			{
				// A post-fader slot runs in the channel's output format; a split slot's node runs in at least stereo
				// (#638), so its plugin is made for that many channels.
				const ChannelFormat base = slot.preFader ? channel.format : output;
				wanted.push_back({&slot, static_cast<uint32_t>(channelCount(slotNodeFormat(base, slot))), false,
					externalSetup(slot.plugin)});
			}
		}
		for (const RenderBus& bus : snapshot.busses)
			for (const RenderSlot& slot : bus.slots)
				wanted.push_back(
					{&slot, static_cast<uint32_t>(channelCount(bus.format)), false, externalSetup(slot.plugin)});
		const audio::DeviceFormat& format = m_device->format();
		m_slots->update(wanted, format.sampleRate, format.blockSize);
		static_cast<void>(pluginProblems()); // not settled any more if it made new ones
		// Latency constraining (the user settings audio.constrainLatency and audio.constrainLatencyThreshold,
		// reference manual p. 994, #119) applies to the slots of channels on a live path: instrument channels,
		// record-enabled audio tracks, group and output channels. Plugins on effect channels are disregarded, and so
		// are an input bus's inserts, which process what tracks record from it.
		std::map<ObjectId, bool> livePath; // per slot: its channel is one
		for (const RenderChannel& channel : snapshot.channels)
		{
			const bool live = channel.type == TrackType::Instrument || channel.type == TrackType::Group ||
				(channel.type == TrackType::Audio && channel.recordEnable);
			for (const RenderSlot& slot : channel.slots)
				livePath[slot.id] = live;
		}
		for (const RenderBus& bus : snapshot.busses)
			if (bus.direction == BusDirection::Output)
				for (const RenderSlot& slot : bus.slots)
					livePath[slot.id] = true;
		for (graph::NodeDesc& node : desc.nodes)
			if (node.kind == graph::NodeKind::PluginSlot)
			{
				const auto liveSlot = livePath.find(node.object);
				const bool live = liveSlot != livePath.end() && liveSlot->second;
				if (!m_constrainLatency || !live)
				{
					// Not constrained: a plugin constraining switched to its low-latency mode goes back to
					// normal, out of the graph while the job thread switches it. Does nothing for the rest.
					m_constrainedOff.erase(node.object);
					m_slots->setLowLatency(node.object, false);
					node.processor = m_slots->processor(node.object);
					continue;
				}
				node.processor = m_slots->processor(node.object);
				if (!node.processor)
				{
					m_constrainedOff.erase(node.object);
					continue;
				}
				const auto slot = std::static_pointer_cast<plugins::PluginSlot>(node.processor);
				m_constrainedOff.erase(node.object); // set again below if it is turned off now
				// One that refused the mode is turned off like one without it, until constraining releases the slot.
				const bool hasLowLatency = plugin::extension<plugin::LowLatency>(slot->plugin()) != nullptr &&
					!m_slots->refusedLowLatency(node.object);
				// A plugin already in its low-latency mode keeps playing even if that still reports more than the
				// threshold: the decision below answers Keep for it, so the graph doesn't drop it for good.
				// A render through external hardware buffers more than the live engine does: that doesn't count.
				const uint32_t buffered =
					m_hardware && externalEffectName(slot->plugin().descriptor().id) ? m_hardware->buffered() : 0;
				switch (constrainDecision(slot->latency() - std::min(slot->latency(), buffered), m_constrainThreshold,
					hasLowLatency, m_slots->lowLatency(node.object)))
				{
				case Constrained::Keep:
					// One that refused to leave the mode is wanted in it again, so the next release asks it again.
					if (m_slots->lowLatency(node.object))
						m_slots->setLowLatency(node.object, true);
					break;
				case Constrained::LowLatency:
					// The plugin leaves the graph while the job thread deactivates, switches and activates it
					// again, so its node gets no processor now: the graph published with it must not run it.
					// It comes back once its job has run, as any reactivated plugin does.
					m_slots->setLowLatency(node.object, true);
					node.processor = nullptr;
					break;
				case Constrained::Off:
					node.processor = nullptr; // turned off: the audio passes the slot unchanged
					m_constrainedOff.insert(node.object);
					break;
				}
			}
	}

	void AudioEngine::attachMidi(const RenderSnapshot& snapshot, graph::GraphDesc& desc, uint64_t generation)
	{
		std::map<ObjectId, std::set<ObjectId>> sources;  // per instrument channel, the MIDI channels routed to it
		std::map<ObjectId, const RenderChannel*> routed; // those MIDI channels
		for (const RenderChannel& channel : snapshot.channels)
			if (channel.type == TrackType::Midi && channel.output.kind == RenderTarget::Kind::Channel)
			{
				sources[snapshot.channels[static_cast<size_t>(channel.output.index)].id].insert(channel.id);
				routed[channel.id] = &channel;
			}

		// What the drum sounds of each MIDI or instrument channel play on an output of their own is taken out of
		// the channel's events in every block, for a MIDI output port (attachPorts) or a SoundTap to another
		// instrument (below). The buffers last across graphs while the channel has sound outputs, so a SoundTap
		// that stays keeps reading the one its channel's strip fills.
		std::map<ObjectId, std::shared_ptr<SoundPortEvents>> soundEvents;
		for (const RenderChannel& channel : snapshot.channels)
			if (!channel.soundOutputs.empty())
			{
				const auto kept = m_soundPorts.find(channel.id);
				soundEvents.emplace(
					channel.id, kept != m_soundPorts.end() ? kept->second : std::make_shared<SoundPortEvents>());
			}

		// A MIDI or instrument track's chase is told by its automation when the track is heard again after playback
		// moved while it was silent, or ran while it was soloed out or disabled (AutomationPlayer::heardAgain). The
		// channel's state is there from the graph before, which had the track while it wasn't heard.
		const auto chaseTrack = [this](const RenderChannel& channel, MidiSequence& sequence, bool forInstrument = false)
		{
			ChaseTrack track = makeChaseTrack(channel.controllers, channel.midiParts, sequence);
			if (const auto state = m_channelStates.find(channel.id); state != m_channelStates.end())
			{
				track.heardAgain = state->second->automation.heardAgain();
				if (channel.type == TrackType::Midi)
					track.channelKinds = channelChaseKinds(channel);
			}
			if (forInstrument && channel.type == TrackType::Midi)
			{
				for (const RenderAutomationLane& lane : channel.automation)
					if (lane.target.type == AutomationTargetType::Mute)
					{
						track.muteLane = lane.points;
						break;
					}
				if (const auto state = m_channelStates.find(channel.id); state != m_channelStates.end())
					track.buttonMuted = state->second->automation.buttonMuted();
			}
			return track;
		};
		std::map<ObjectId, std::shared_ptr<MidiSequencer>> sequencers;
		for (const RenderChannel& channel : snapshot.channels)
			if (channel.type == TrackType::Midi || channel.type == TrackType::Instrument)
			{
				const auto kept = m_sequencers.find(channel.id);
				sequencers[channel.id] = kept != m_sequencers.end() ? kept->second : std::make_shared<MidiSequencer>();
			}
		// What a channel, or the feed of a layer (RenderChannel::layerFeed), plays, without where it goes.
		const auto makeSequence = [this, generation](const RenderChannel& channel)
		{
			auto sequence = std::make_unique<MidiSequence>();
			sequence->generation = generation;
			sequence->notes = channel.notes;
			sequence->controllers = channel.controllers;
			sequence->expressions = channel.expressions;
			sequence->modifiers = channel.modifiers;
			sequence->hmtType = channel.hmtType;
			sequence->hmtDepth = channel.hmtDepth;
			sequence->liveInput = channel.liveInput;
			sequence->articulations = channel.articulations;
			sequence->drumInput = channel.drumInput;
			sequence->inputChannel = channel.inputChannel;
			// Only a track with MIDI thru has something to leave out.
			if (channel.monitor || channel.recordEnable)
				sequence->thruFilter = m_thruFilter;
			sequence->thruOff = !m_recordEnableThru && channel.recordEnable && !channel.monitor;
			sequence->expressionBypass = channel.expressionBypass;
			sequence->expressionInputs = channel.expressionInputs;
			sequence->expressesMidi = channel.expressesMidi;
			sequence->overdubs = channel.overdubsExpression;
			sequence->latches = channel.latchesExpression;
			sequence->inserts = channel.midiInserts;
			sequence->sends = channel.midiSends;
			sequence->preNotes = channel.preNotes;
			sequence->preExpressions = channel.preExpressions;
			sequence->preControllers = channel.preControllers;
			sequence->preCompiled = channel.preCompiled;
			// Resolve snapshot-local output indices on the command thread. Slots never change, so a sounding note
			// keeps its destination even when a new map has a different list of outputs.
			const auto resolve = [this, &channel](auto& events)
			{
				for (auto& event : events)
					if (event.output > 0)
						event.output = soundOutputId(channel.soundOutputs.at(event.output - 1));
			};
			resolve(sequence->notes);
			resolve(sequence->preNotes);
			resolve(sequence->expressions);
			resolve(sequence->preExpressions);
			resolve(sequence->controllers);
			resolve(sequence->preControllers);
			resolve(sequence->drumInput);
			return sequence;
		};
		std::map<ObjectId, std::shared_ptr<processors::InputTransformerProcessor>> transformers;
		std::map<ObjectId, Instrument> instruments;
		const bool replaced = snapshot.opened != m_opened; // another project
		// The tempo where the transport is, for a sampler that warps its sample in sync with the project.
		const double tempo = snapshot.tempo.bpmAt(snapshot.tempo.toTicks(m_transport.position(), snapshot.sampleRate));
		for (const RenderChannel& channel : snapshot.channels)
		{
			if (channel.type != TrackType::Midi && channel.type != TrackType::Instrument)
				continue;
			const std::shared_ptr<MidiSequencer>& sequencer = sequencers.at(channel.id);
			std::unique_ptr<MidiSequence> sequence = makeSequence(channel);
			for (size_t s = 0; s < channel.midiSendOutputs.size(); ++s)
			{
				if (const int output = channel.midiSendOutputs[s]; output >= 0)
					sequence->sendOutputs[s] = snapshot.channels[static_cast<size_t>(output)].id;
				// A send to the track's own port merges with its output, as one to its own instrument does.
				if (sequence->sends.slots[s].port == midiOutputPort(channel))
					sequence->sends.slots[s].port.clear();
			}
			// An instrument chases the controller events of the MIDI tracks routed to it with its own, so the latest of
			// each kind wins, whichever track it is on; not those of a track that its mute button mutes, as the
			// automation of the block has it (ChaseTrack::buttonMuted), nor of one whose mute lane mutes where playback
			// lands (ChaseTrack::muteLane); a track new to the engine has no automation yet, so its mute button in the
			// snapshot decides. A routed track chases its own into its strip alone (MidiSequence::chaseIntoStrip),
			// which learns its pedals from it and, muted where playback lands, keeps the values for unmuting
			// (ChannelStrip::chaseFrom). Both are told when the track is heard again, so that its strip learns the
			// pedals that the instrument's chase presses then.
			sequence->chase.push_back(chaseTrack(channel, *sequence));
			sequence->chaseIntoStrip = routed.count(channel.id) != 0;
			if (channel.type == TrackType::Instrument)
				for (const ObjectId source : sources[channel.id])
					if (!routed.at(source)->muted || m_channelStates.count(source) != 0)
						sequence->chase.push_back(chaseTrack(*routed.at(source), *sequence, true));
			if (channel.type == TrackType::Instrument)
				for (const RenderChannel& source : snapshot.channels)
				{
					const bool sends =
						std::any_of(source.midiSendOutputs.begin(), source.midiSendOutputs.end(), [&](int output)
							{ return output >= 0 && snapshot.channels[static_cast<size_t>(output)].id == channel.id; });
					if (sends || sources[channel.id].count(source.id) != 0)
						sequence->liveSources.push_back(
							{sequencers.at(source.id)->liveControls(), !sends || source.type == TrackType::Midi});
				}
			sequence->layer = channel.layer;
			sequence->layerMuted = channel.layerMuted;
			sequence->layerPedals = channel.layerPedals;
			if (channel.layerOf >= 0)
				sequence->layerSource = sequencers.at(snapshot.channels[static_cast<size_t>(channel.layerOf)].id);
			if (channel.layerFeed)
			{
				const RenderChannel& feed = *channel.layerFeed;
				sequence->feed = makeSequence(feed);
				sequence->feed->chase.push_back(chaseTrack(feed, *sequence->feed));
				for (const RenderAutomationLane& lane : feed.automation)
					if (lane.target.type == AutomationTargetType::Mute)
						sequence->feedMute = lane.points;
				// The pedals held in the source's input come through the feed, not through the layer's own.
				if (sequence->layerSource)
					sequence->liveSources.push_back({sequence->layerSource->liveControls(), false});
			}
			// A track keeps its input transformer once it had rules, so the notes they changed end where they sound.
			// The sequencer runs it on the input it takes from its queue, on whichever thread processes its chain.
			if (const auto old = m_inputTransformers.find(channel.id); old != m_inputTransformers.end())
				transformers[channel.id] = old->second;
			else if (!channel.inputTransformer.empty())
				transformers[channel.id] =
					std::make_shared<processors::InputTransformerProcessor>(sequencer->input().capacity());
			if (const auto found = transformers.find(channel.id); found != transformers.end())
			{
				sequence->inputTransformer = found->second;
				sequence->inputTransformerRules = channel.inputTransformer;
			}
			sequencer->setSequence(std::move(sequence), m_blocks);
			sequencer->setChase(m_chase);

			std::shared_ptr<graph::Processor> processor = sequencer;
			if (channel.type == TrackType::Instrument)
			{
				const std::set<ObjectId>& from = sources[channel.id];
				Instrument instrument;
				const auto old = m_instruments.find(channel.id);
				// A plugin instrument runs in a slot of its own (#73); it is made again when the slot's processor comes
				// or goes, e.g. while the plugin is loading or after it failed.
				std::shared_ptr<graph::Processor> pluginProcessor;
				if (channel.instrumentSlot && m_slots)
					pluginProcessor = m_slots->processor(channel.instrumentSlot->id);
				// A return may play a further output of another channel's plugin, which its slot's processor holds.
				std::shared_ptr<plugins::PluginSlot> outputOf;
				if (channel.outputOf >= 0 && m_slots)
					outputOf = m_slots->processor(snapshot.channels[static_cast<size_t>(channel.outputOf)].id);
				const bool samePlaying = old == m_instruments.end() ||
					((!channel.instrumentSlot || old->second.playing == pluginProcessor) &&
						old->second.outputOf == outputOf && old->second.outputPort == channel.outputPort);
				if (old != m_instruments.end() && old->second.id == channel.instrument && samePlaying)
				{
					instrument = old->second;
					instrument.sends.clear(); // those that stay come back below
					// A MIDI track that left can't end its notes here any more: the audio thread ends them when it
					// starts the new program, after the last block in which the track could still start notes.
					for (const ObjectId source : instrument.sources)
						if (from.count(source) == 0)
						{
							PendingRelease release{channel.id, source, instrument.channel, m_sequencers.at(source),
								nullptr, nullptr, 0, generation, nullptr, 0};
							if (m_programs)
								release.delivered = m_programs->latest().graph.routedMidiNotes(source, channel.id);
							m_releases.push_back(std::move(release));
						}
				}
				else
				{
					// Unknown ids play nothing; projects are checked when they load (projectFromJson).
					instrument.id = channel.instrument;
					std::shared_ptr<graph::Processor> played = pluginProcessor;
					instrument.outputOf = outputOf;
					instrument.outputPort = channel.outputPort;
					if (outputOf)
					{
						played = std::make_shared<plugins::PluginSlotOutput>(outputOf, channel.outputPort);
					}
					else if (!channel.instrumentSlot)
					{
						if (channel.instrument == "sampler")
							played = instrument.player = std::make_shared<processors::Sampler>();
						else if (channel.instrument == "drumMachine")
							played = instrument.player = std::make_shared<processors::DrumMachine>();
						else if (processors::isInstrument(channel.instrument))
							played = processors::createBuiltin(channel.instrument);
					}
					instrument.playing = played;
					instrument.channel =
						std::make_shared<InstrumentChannel>(sequencer, std::move(played), ++m_instrumentSerial);
				}
				// The sampler swaps its sample while it plays (sample hot swap), the drum machine its pads'. The sample
				// loader reads a new one on its own thread, and the instrument plays the one before, or nothing, until
				// updateSamples hands it over (#1122). An instrument of another project, which took over the
				// instrument of a channel with the same id, plays nothing until then: the sample before is the other
				// project's. It lets go of a sample once the audio thread has moved on, by the next update.
				if (instrument.player)
				{
					instrument.player->collect();
					instrument.loaded.resize(channel.samples.size());
					instrument.states.resize(channel.samples.size());
					for (size_t slot = 0; slot < channel.samples.size(); ++slot)
					{
						const std::string& sample = channel.samples[slot];
						std::string& loaded = instrument.loaded[slot];
						if (sample != loaded && !loaded.empty() && (sample.empty() || replaced))
						{
							instrument.player->setSample(slot, std::make_shared<const processors::Sample>());
							loaded.clear();
							instrument.states[slot] = processors::SampleStatus::Loaded;
						}
						if (sample != loaded)
							(m_renderSamples != nullptr ? *m_renderSamples : m_sampleLoader).request(sample);
					}
				}
				instrument.samples = channel.samples;
				if (auto* drums = dynamic_cast<processors::DrumMachine*>(instrument.player.get()))
				{
					drums->setPadValues(channel.instrumentParameters, automatedInstrumentParameters(channel));
				}
				else if (auto* sampler = dynamic_cast<processors::Sampler*>(instrument.player.get()))
				{
					sampler->setWarpWorker(&m_warps);
					sampler->setModulationValues(channel.instrumentParameters, tempo);
				}
				instrument.sources = from;
				instrument.channel->playsToPort(!midiOutputPort(channel).empty());
				processor = instrument.channel;
				// Its drum sounds on an output of their own leave for it before its instrument gets them.
				if (const auto sounds = soundEvents.find(channel.id); sounds != soundEvents.end())
					instrument.channel->playsSoundPorts(sounds->second);
				instruments[channel.id] = instrument;
			}
			const int source = sourceNode(channel.id);
			if (source >= 0)
				desc.nodes[static_cast<size_t>(source)].processor = processor;
		}

		// The MIDI sends to other instrument tracks, in the order of their nodes (graph::describe). A send keeps its
		// way while it plays to the same instrument; one that goes leaves its notes to end there.
		size_t sendNode = 0;
		std::map<std::pair<ObjectId, size_t>, StripSend> stripSends;
		// A send's own strip around its tap, which silences it with the track.
		const auto sendStrip = [&](const RenderChannel& channel, const std::shared_ptr<ChannelState>& state,
								   std::shared_ptr<MidiSendTap> tap)
		{
			// Only the track's mute automation: its controllers already went through the send effect.
			std::unique_ptr<ChannelAutomation> automation = channelAutomation(channel, snapshot.maxVolume);
			automation->lanes.erase(
				std::remove_if(automation->lanes.begin(), automation->lanes.end(),
					[](const PlayedLane& lane) { return lane.target.type != AutomationTargetType::Mute; }),
				automation->lanes.end());
			if (!automation->sameContent(state->automation.latest()))
			{
				automation->generation = generation;
				state->automation.setAutomation(std::move(automation), m_blocks);
			}
			auto strip = std::make_shared<ChannelStrip>(state, std::move(tap), Panning{}, std::nullopt, channel.quiet);
			strip->playsMidiTrack();
			strip->chasedWhenHeard({}, sequencers.at(channel.id));
			strip->playsProject(snapshot.opened);
			return strip;
		};
		for (const RenderChannel& channel : snapshot.channels)
			for (size_t s = 0; s < channel.midiSendOutputs.size(); ++s)
			{
				if (channel.midiSendOutputs[s] == -1)
					continue;
				while (desc.nodes[sendNode].kind != graph::NodeKind::MidiSend)
					++sendNode;
				if (channel.midiSendOutputs[s] == -2)
				{
					const std::pair<ObjectId, size_t> key{channel.id, s};
					const std::string& port = channel.midiSends.slots[s].port;
					const auto old = m_stripSends.find(key);
					const auto state =
						old != m_stripSends.end() && old->second.port == port && m_opened == snapshot.opened
						? old->second.state
						: std::make_shared<ChannelState>();
					stripSends[key] = {static_cast<int>(sendNode), port, state};
					desc.nodes[sendNode++].processor =
						sendStrip(channel, state, std::make_shared<MidiSendTap>(sequencers.at(channel.id), s));
					continue;
				}
				const ObjectId target = snapshot.channels[static_cast<size_t>(channel.midiSendOutputs[s])].id;
				Instrument& instrument = instruments.at(target);
				const std::pair<ObjectId, size_t> key{channel.id, s};
				const auto old = m_instruments.find(target);
				std::shared_ptr<MidiSendTap> tap;
				if (old != m_instruments.end() && old->second.channel == instrument.channel)
					if (const auto kept = old->second.sends.find(key); kept != old->second.sends.end())
						tap = kept->second;
				const bool stays = tap != nullptr;
				if (!tap)
					tap = std::make_shared<MidiSendTap>(sequencers.at(channel.id), s, ++m_sendSerial);
				instrument.sends[key] = tap;
				// Solo and disable don't silence what an instrument track sends, only its audio, nor does its mute,
				// unless a render plays the send in place of one to a MIDI port.
				if (channel.type != TrackType::Midi && !channel.midiSends.slots[s].followsMute)
				{
					desc.nodes[sendNode++].processor = tap;
					continue;
				}
				const auto oldStrip = m_stripSends.find(key);
				const auto state = stays && oldStrip != m_stripSends.end() && oldStrip->second.port.empty()
					? oldStrip->second.state
					: std::make_shared<ChannelState>();
				stripSends[key] = {static_cast<int>(sendNode), {}, state};
				auto strip = sendStrip(channel, state, tap);
				strip->playsSend(tap->id());
				desc.nodes[sendNode++].processor = std::move(strip);
			}
		for (const auto& [id, instrument] : instruments)
		{
			std::vector<std::shared_ptr<MidiSendTap>> taps;
			taps.reserve(instrument.sends.size());
			for (const auto& entry : instrument.sends)
				taps.push_back(entry.second);
			instrument.channel->playsSends(std::move(taps), generation, m_blocks);
		}
		for (const auto& [id, old] : m_instruments)
		{
			const auto now = instruments.find(id);
			if (now == instruments.end() || now->second.channel != old.channel)
				continue;
			for (const auto& [key, tap] : old.sends)
				if (now->second.sends.count(key) == 0)
					m_releases.push_back(
						{id, key.first, old.channel, nullptr, tap, nullptr, key.second, generation, nullptr, 0});
		}

		for (graph::NodeDesc& node : desc.nodes)
			if (node.kind == graph::NodeKind::LayerInput)
				node.processor = std::make_shared<OrderingNode>();

		// The drum sounds' ways to other instrument tracks, in the order of their nodes (graph::describe). A sound
		// keeps its way while it plays to the same instrument; one that goes leaves its notes to end there.
		size_t soundNode = 0;
		for (const RenderChannel& channel : snapshot.channels)
		{
			const auto sounds = soundEvents.find(channel.id);
			if (sounds == soundEvents.end())
				continue;
			std::vector<ObjectId> targets;
			for (const std::string& output : channel.soundOutputs)
			{
				const ObjectId target = instrumentSoundOutput(output);
				if (target == 0 || std::find(targets.begin(), targets.end(), target) != targets.end())
					continue;
				const auto found = std::find_if(snapshot.channels.begin(), snapshot.channels.end(),
					[target](const RenderChannel& candidate)
					{ return candidate.id == target && candidate.type == TrackType::Instrument; });
				if (found == snapshot.channels.end())
					continue;
				targets.push_back(target);
				while (desc.nodes[soundNode].kind != graph::NodeKind::SoundOutput)
					++soundNode;
				const uint32_t id = soundOutputId(output);
				auto tap = std::make_shared<SoundTap>(sounds->second, id);
				const auto old = m_instruments.find(target);
				if (old != m_instruments.end() && old->second.channel == instruments.at(target).channel)
					if (const auto kept = old->second.soundTaps.find({channel.id, id});
						kept != old->second.soundTaps.end())
						tap = kept->second;
				instruments.at(target).soundTaps[{channel.id, id}] = tap;
				desc.nodes[soundNode++].processor = tap;
			}
		}
		for (const auto& [id, old] : m_instruments)
		{
			const auto now = instruments.find(id);
			if (now == instruments.end() || now->second.channel != old.channel)
				continue;
			for (const auto& [key, tap] : old.soundTaps)
				if (now->second.soundTaps.count(key) == 0)
				{
					PendingRelease release{
						id, key.first, old.channel, nullptr, nullptr, nullptr, 0, generation, nullptr, 0};
					release.departedSound = tap;
					release.soundOutput = key.second;
					m_releases.push_back(std::move(release));
				}
		}
		m_sequencers = std::move(sequencers);
		m_inputTransformers = std::move(transformers);
		m_instruments = std::move(instruments);
		m_stripSends = std::move(stripSends);
		m_soundPorts = std::move(soundEvents);
		m_opened = snapshot.opened;
		{
			const std::scoped_lock lock(m_exportMeters.mutex);
			if (m_exportMeters.opened != m_opened) // another project's channels can have the same ids
			{
				m_exportMeters.opened = m_opened;
				m_exportMeters.renderer = nullptr;
				m_exportMeters.maxima.clear();
				m_exportMeters.mainMaxima = {};
				m_exportMeters.truePeakHold = {};
			}
		}
		updateSamples();
		updateWarps();
	}

	std::set<std::string> AudioEngine::updateSamples()
	{
		std::set<std::string> waiting;
		for (auto& entry : m_instruments)
		{
			Instrument& instrument = entry.second;
			if (!instrument.player || instrument.loaded == instrument.samples)
				continue;
			instrument.player->collect();
			for (size_t slot = 0; slot < instrument.samples.size(); ++slot)
			{
				const std::string& path = instrument.samples[slot];
				if (instrument.loaded[slot] == path)
					continue;
				if (std::shared_ptr<const processors::Sample> sample =
						(m_renderSamples != nullptr ? *m_renderSamples : m_sampleLoader).sample(path))
				{
					const processors::SampleStatus state = sample->status;
					instrument.player->setSample(slot, std::move(sample));
					instrument.loaded[slot] = path;
					instrument.states.resize(instrument.loaded.size());
					instrument.states[slot] = state;
				}
				else
				{
					waiting.insert(path);
				}
			}
		}
		if (m_renderSamples == nullptr)
			m_sampleLoader.keepOnly(waiting);
		return waiting;
	}

	void AudioEngine::setSampleReader(SampleLoader::Read read)
	{
		m_sampleLoader.setRead(std::move(read));
	}

	void AudioEngine::updateWarps()
	{
		std::set<std::pair<const processors::Sample*, processors::WarpStyle>> wanted;
		for (auto& entry : m_instruments)
		{
			auto* sampler = dynamic_cast<processors::Sampler*>(entry.second.player.get());
			if (sampler == nullptr)
				continue;
			sampler->publishWarpedSample();
			if (const auto pending = sampler->pendingWarp())
				wanted.insert(*pending);
		}
		m_warps.keepOnly(wanted);
	}

	bool AudioEngine::warpsPending() const
	{
		return std::any_of(m_instruments.begin(), m_instruments.end(),
			[](const auto& entry)
			{
				const auto* sampler = dynamic_cast<const processors::Sampler*>(entry.second.player.get());
				return sampler != nullptr && sampler->pendingWarp().has_value();
			});
	}

	void AudioEngine::postWarpUpdate()
	{
		if (m_engine != nullptr && !m_updatingWarps.exchange(true))
			m_engine->post("audio.updateWarps");
	}

	std::set<std::string> AudioEngine::waitForSamples(std::chrono::milliseconds timeout)
	{
		// Only for the files that samplers wait for, not for one being read that none wants any more.
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		do
		{
			if (m_renderJob != nullptr)
				m_renderJob->checkCancelled();
			const auto remaining =
				std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
			const auto chunk = m_renderJob != nullptr ? std::min(remaining, std::chrono::milliseconds(50)) : remaining;
			if ((m_renderSamples != nullptr ? *m_renderSamples : m_sampleLoader).waitUntilRead(chunk, updateSamples()))
				break;
		} while (std::chrono::steady_clock::now() < deadline);
		return updateSamples();
	}

	void AudioEngine::postSampleUpdate()
	{
		if (m_engine != nullptr && !m_updatingSamples.exchange(true))
			m_engine->post("audio.updateSamples");
	}

	namespace
	{
		// Where a send goes, as ChannelState::SendGain keeps it: a plugin's side-chain input (#74), a child bus or a
		// channel.
		ObjectId sendDestination(const RenderSnapshot& snapshot, const RenderSend& send)
		{
			if (send.sideChain != 0)
				return send.sideChain;
			return send.bus >= 0 ? snapshot.busses[static_cast<size_t>(send.bus)].id
								 : snapshot.channels[static_cast<size_t>(send.destination)].id;
		}
	}

	std::vector<AudioEngine::GoingSend> AudioEngine::goingSends(const RenderSnapshot& snapshot) const
	{
		struct Destination
		{
			int channel = 0;
			int bus = -1;           // a child bus of the channel
			ObjectId sideChain = 0; // a plugin on the channel (RenderSend::sideChain)
		};
		std::map<ObjectId, Destination> indices;
		for (size_t i = 0; i < snapshot.channels.size(); ++i)
		{
			const RenderChannel& channel = snapshot.channels[i];
			// Sends reach other channels than these only through their hosted instrument's side-chain input, also when
			// the instrument doesn't run anymore.
			const bool input = channel.type == TrackType::Group || channel.type == TrackType::Effect ||
				channel.type == TrackType::Folder;
			indices[channel.id] = {static_cast<int>(i), -1, input ? 0 : channel.id};
			for (const RenderSlot& slot : channel.slots)
				indices[slot.id] = {static_cast<int>(i), -1, slot.id};
		}
		for (size_t i = 0; i < snapshot.busses.size(); ++i)
			if (const auto parent = indices.find(snapshot.busses[i].parentChannel); parent != indices.end())
				indices[snapshot.busses[i].id] = {parent->second.channel, static_cast<int>(i)};
		std::vector<GoingSend> going;
		for (size_t i = 0; i < snapshot.channels.size(); ++i)
		{
			const RenderChannel& channel = snapshot.channels[i];
			const auto state = m_channelStates.find(channel.id);
			if (state == m_channelStates.end() || state->second->sendsProject != snapshot.opened)
				continue;
			for (size_t number = 0; number < g_maxSends; ++number)
			{
				std::pair<ObjectId, uint32_t> destination{0, 0}; // where the send goes now, with its side-chain input
				for (const RenderSend& send : channel.sends)
					if (static_cast<size_t>(send.number) == number)
						destination = {sendDestination(snapshot, send), send.sideChainInput};
				const auto& gains = state->second->sends[number];
				std::vector<GoingSend> sends;
				for (size_t slot = 0; slot < gains.size(); ++slot)
				{
					const auto to = indices.find(gains[slot].destination);
					if (to != indices.end() &&
						std::pair{gains[slot].destination, gains[slot].sideChainInput} != destination &&
						gains[slot].gain.load(std::memory_order_relaxed) > 0.0f)
					{
						const ChannelFormat target = to->second.bus >= 0
							? snapshot.busses[static_cast<size_t>(to->second.bus)].format
							: snapshot.channels[static_cast<size_t>(to->second.channel)].format;
						sends.push_back(
							{{static_cast<int>(i), to->second.channel, gains[slot].preFader, to->second.bus,
								 static_cast<uint32_t>(number), static_cast<uint32_t>(slot), to->second.sideChain,
								 sendPannerFor(channel.format, target), gains[slot].sideChainInput},
								number, slot});
					}
				}
				if (sends.size() == gains.size() && destination.first != 0)
				{
					const auto load = [&gains](const GoingSend& send)
					{ return gains[send.slot].gain.load(std::memory_order_relaxed); };
					sends.erase(load(sends[0]) < load(sends[1]) ? sends.begin() : sends.begin() + 1);
				}
				going.insert(going.end(), sends.begin(), sends.end());
			}
		}
		return going;
	}

	void AudioEngine::delayAutomation(
		const RenderSnapshot& snapshot, const graph::GraphDesc& desc, Program& program) const
	{
		const graph::CompiledGraph& graph = program.graph;
		std::map<ObjectId, int> slotNodes;
		struct BusNode
		{
			int node = -1;
			BusStrip* strip = nullptr;
		};
		std::map<ObjectId, BusNode> busSources;
		std::map<ObjectId, BusNode> busFaders; // the nodes that run the busses' faders
		for (size_t n = 0; n < desc.nodes.size(); ++n)
		{
			const graph::NodeDesc& node = desc.nodes[n];
			if (node.kind == graph::NodeKind::PluginSlot)
				slotNodes[node.object] = static_cast<int>(n);
			else if (auto* strip = dynamic_cast<BusStrip*>(node.processor.get()))
				(node.kind == graph::NodeKind::BusSource ? busSources : busFaders)[node.object] = {
					static_cast<int>(n), strip};
		}
		// A bus plays what arrives. Its first node plays the automation of all of them, if it has slots.
		for (size_t b = 0; b < snapshot.busses.size(); ++b)
		{
			const RenderBus& bus = snapshot.busses[b];
			const auto fader = busFaders.find(bus.id);
			if (fader == busFaders.end())
				continue;
			const auto source = busSources.find(bus.id);
			const BusNode& first = source != busSources.end() ? source->second : fader->second;
			AutomationDelays delays;
			delays.pre = graph.inputLatency(first.node);
			delays.strip = graph.inputLatency(fader->second.node);
			delays.fader =
				graph.pathLatency(static_cast<int>(b)); // the direct routing switches come after its own node
			for (size_t slot = 0; slot < bus.slots.size() && slot < delays.slots.size(); ++slot)
				if (const auto node = slotNodes.find(bus.slots[slot].id); node != slotNodes.end())
					delays.slots.at(slot) = graph.inputLatency(node->second);
			first.strip->delayAutomation(delays);
		}
		for (size_t i = 0; i < snapshot.channels.size(); ++i)
		{
			const RenderChannel& channel = snapshot.channels[i];
			const int faderNode = static_cast<int>(snapshot.busses.size() + i);
			const int source = sourceNode(channel.id);
			auto* const strip = dynamic_cast<ChannelStrip*>(desc.nodes[static_cast<size_t>(source)].processor.get());
			auto* const fader = dynamic_cast<ChannelStrip*>(desc.nodes[static_cast<size_t>(faderNode)].processor.get());
			if (strip == nullptr || fader == nullptr)
				continue;
			AutomationDelays delays;
			delays.fader = graph.pathLatency(faderNode);
			if (channel.type == TrackType::Instrument)
				delays.instrument = graph.inputLatency(source);
			delays.strip = delays.fader - fader->sectionsLatency();
			delays.pre = source == faderNode ? delays.strip : graph.pathLatency(source);
			for (size_t slot = 0; slot < channel.slots.size() && slot < delays.slots.size(); ++slot)
				if (const auto node = slotNodes.find(channel.slots[slot].id); node != slotNodes.end())
					delays.slots.at(slot) = graph.inputLatency(node->second);
			strip->delayAutomation(delays);
			if (delays.fader != 0)
				program.faderDelays.emplace(channel.id, delays.fader);
		}
	}

	void AudioEngine::followFaderWrites(const graph::TransportBlock& transport) noexcept
	{
		if (!transport.playing)
			m_faderClock = {};
		for (size_t s = 0; s < transport.segmentCount; ++s)
		{
			const graph::TransportSegment& segment = transport.segments[s];
			TransportStamp& end = m_faderClock.end;
			if (end.position != segment.position || end.locates != segment.locates || end.lap != segment.cycleLaps ||
				end.arrangerJumps != segment.arrangerJumps)
				m_faderClock.start = segment.position;
			end = {true, segment.position + segment.frames, segment.cycleLaps, segment.arrangerJumps, segment.locates};
		}
		m_faderClockForWrites.writeBuffer() = m_faderClock;
		m_faderClockForWrites.publish();
	}

	FaderWritePosition AudioEngine::faderWritePosition(ObjectId channel, const Json& transport)
	{
		if (!m_programs)
			return {};
		const Program* playing = m_programs->used();
		const Program& program = playing != nullptr ? *playing : m_programs->latest();
		const auto found = program.faderDelays.find(channel);
		if (found == program.faderDelays.end())
			return {};
		FaderWritePosition at;
		at.delay = found->second;
		m_faderClockForWrites.update();
		const FaderClock& clock = m_faderClockForWrites.readBuffer();
		if (clock.end.playing && clock.end.lap == transport.at("laps").get<uint64_t>() &&
			clock.end.locates == transport.at("locates").get<uint64_t>() &&
			clock.end.arrangerJumps == transport.at("arrangerJumps").get<uint64_t>())
		{
			at.start = clock.start;
			const int64_t position = transport.at("position").get<int64_t>() - at.delay;
			if (position >= at.start)
				at.position = position;
		}
		return at;
	}

	void AudioEngine::attachStrips(
		const RenderSnapshot& snapshot, graph::GraphDesc& desc, const std::vector<GoingSend>& going)
	{
		std::map<ObjectId, std::shared_ptr<ChannelState>> states;
		const size_t firstChannel = snapshot.busses.size();
		std::map<ObjectId, size_t> slotNodes;
		for (size_t n = 0; n < desc.nodes.size(); ++n)
			if (desc.nodes[n].kind == graph::NodeKind::PluginSlot)
				slotNodes[desc.nodes[n].object] = n;
		// With listenMode pfl, the listen nodes read their channel's pre-fader tap, which the channel's fader writes
		// here, as it does for the pre-fader sends.
		const bool listenPreFader = m_controlRoom.listenPreFader();
		std::set<ObjectId> listenChannels;
		for (const graph::NodeDesc& node : desc.nodes)
			if (node.kind == graph::NodeKind::Listen)
				listenChannels.insert(node.object); // a channel with a listen node, listening or gliding out
		std::map<ObjectId, std::shared_ptr<PreFaderTap>> listenTaps;
		// A side-chain source's gain state belongs to the channel the slot is on, which any source channel's loop
		// reaches, so every channel's state is there before the strips are attached.
		for (const RenderChannel& channel : snapshot.channels)
		{
			const auto kept = m_channelStates.find(channel.id);
			states[channel.id] = kept != m_channelStates.end() ? kept->second : std::make_shared<ChannelState>();
		}
		for (const RenderBus& bus : snapshot.busses)
		{
			const auto kept = m_channelStates.find(bus.id);
			states[bus.id] = kept != m_channelStates.end() ? kept->second : std::make_shared<ChannelState>();
		}
		size_t sendNode = 0;
		for (size_t i = 0; i < snapshot.channels.size(); ++i)
		{
			const RenderChannel& channel = snapshot.channels[i];
			const auto kept = m_channelStates.find(channel.id);
			const std::shared_ptr<ChannelState>& state = states.at(channel.id);
			std::unique_ptr<ChannelAutomation> automation = channelAutomation(channel, snapshot.maxVolume);
			if (kept != m_channelStates.end())
			{
				// A fader or pre gain set to another value glides there.
				for (PlayedLane& lane : automation->lanes)
					for (const PlayedLane& old : state->automation.latest().lanes)
						lane.smooth = lane.smooth ||
							(lane.glides() && lane.target == old.target && lane.points.empty() && old.points.empty() &&
								lane.staticValue != old.staticValue);
			}
			if (kept == m_channelStates.end() || !automation->sameContent(state->automation.latest()))
			{
				automation->generation = m_generation;
				state->automation.setAutomation(std::move(automation), m_blocks);
			}
			std::shared_ptr<const std::vector<float>> decodeGains;
			if (channel.panner == Panner::Decoder && channel.panned != ChannelFormat::None)
				decodeGains =
					std::make_shared<std::vector<float>>(conversionGains(channel.format, channel.panned, 1.0));
			std::shared_ptr<const BinauralFilters> binaural;
			std::shared_ptr<BinauralState> binauralState;
			if (channel.panner == Panner::Decoder && channel.panned == ChannelFormat::Stereo)
			{
				binaural = binauralFilters(ambisonicsOrder(channel.format), snapshot.sampleRate);
				if (binaural)
				{
					const size_t needed = binaural->components * binaural->taps * 2;
					if (!state->binauralState || state->binauralState->components != binaural->components ||
						state->binauralState->taps != binaural->taps || state->binauralState->delay.size() != needed)
					{
						state->binauralState = std::make_shared<BinauralState>();
						state->binauralState->components = binaural->components;
						state->binauralState->taps = binaural->taps;
						state->binauralState->delay.assign(needed, 0.0f);
					}
					binauralState = state->binauralState;
				}
			}
			if (!binauralState)
				state->binauralState.reset();
			// The format converter, where it takes the place of the channel's panner (#188, p. 835): its downmix and
			// the filters of its LFE low-pass and phase shift, built here and nowhere near the audio thread.
			std::shared_ptr<const ConverterMatrix> converter;
			if (channel.panner == Panner::Converter && channel.panned != ChannelFormat::None)
			{
				auto matrix = std::make_shared<ConverterMatrix>();
				matrix->inputs = static_cast<size_t>(std::max(channelCount(channel.format), 0));
				matrix->outputs = static_cast<size_t>(std::max(channelCount(channel.panned), 0));
				matrix->from = channel.format;
				matrix->sampleRate = snapshot.sampleRate;
				matrix->gains = formatConverterGains(
					channel.format, channel.panned, channel.converter, panGains(snapshot.panLaw, 0.0).first);
				matrix->filters.build(channel.format, snapshot.sampleRate, channel.converter.lfeLowPass,
					channel.converter.ltRt && channel.converter.ltRtPhaseShift &&
						ltRtConversion(channel.format, channel.panned));
				converter = std::move(matrix);
				if (!state->converter)
					state->converter = std::make_shared<downmix::FilterStates>();
				// The gains it glides from the last graph's, sized here so that the audio thread never allocates them.
				prepareConverterGains(state->converterGains, converter->gains);
			}
			const Panning panning{channel.panner, channel.stereoPanner, channel.panBypass, snapshot.panLaw,
				channel.panned, decodeGains, binaural, binauralState, &m_headTracking, channel.sections.speakers,
				channel.objectMode, converter, converter != nullptr ? state->converter : nullptr,
				converter != nullptr ? state->converterGains : nullptr};
			// The limiter's look-ahead counts while it is on or its automation could turn it on.
			const bool lookAhead = channel.sections.limiter.on ||
				std::any_of(channel.automation.begin(), channel.automation.end(),
					[](const RenderAutomationLane& lane)
					{
						return lane.target ==
							AutomationTarget{AutomationTargetType::Strip, StripParameter::LimiterOn, 0, 0, 0};
					});
			std::optional<Monitoring> monitoring;
			// What a track records from is monitored as a device input is: the input bus, or the channel or output bus
			// whose audio the graph feeds it (reference manual pp. 472-473).
			if (channel.input >= 0 || channel.inputMix.kind != RenderTarget::Kind::None)
				monitoring = Monitoring{channel.monitor, channel.recordEnable, m_autoMonitoring};
			graph::NodeDesc& node = desc.nodes[firstChannel + i];
			const auto source = static_cast<size_t>(sourceNode(channel.id));
			// The mute button mutes through the fader's mute (channelAutomation), which mute automation takes over in
			// the same change, without a gap; the strips' silence is the rest (RenderChannel::quiet).
			const bool silent = channel.quiet;
			std::shared_ptr<ChannelStrip> fader;
			std::shared_ptr<ChannelStrip> sourceStrip; // the strip that runs the source
			if (source == firstChannel + i)
			{
				fader = std::make_shared<ChannelStrip>(
					state, node.processor, panning, monitoring, silent, StripPart::Whole, lookAhead);
				sourceStrip = fader;
			}
			else
			{
				// Plugin slots between them: the source node plays the source and the automation, the slot nodes
				// give their plugins their automation, the channel's node fades.
				std::vector<const graph::Processor*> plugins;
				std::vector<ObjectId> slotIds;
				for (size_t index = 0; index < channel.slots.size(); ++index)
				{
					graph::NodeDesc& slot = desc.nodes[slotNodes.at(channel.slots[index].id)];
					plugins.push_back(slot.processor.get());
					slotIds.push_back(channel.slots[index].id);
					if (slot.processor)
						slot.processor =
							std::make_shared<SlotStrip>(state, slot.processor, static_cast<uint8_t>(index));
				}
				graph::NodeDesc& sourceDesc = desc.nodes[source];
				sourceStrip = std::make_shared<ChannelStrip>(state, sourceDesc.processor, panning, monitoring, silent,
					StripPart::Source, false, std::move(plugins), std::move(slotIds));
				sourceDesc.processor = sourceStrip;
				fader = std::make_shared<ChannelStrip>(
					state, nullptr, panning, std::nullopt, silent, StripPart::Fader, lookAhead);
			}
			node.processor = fader;
			sourceStrip->mixesClips(needsClipPlayer(channel));
			for (ChannelStrip* strip : {sourceStrip.get(), fader.get()})
				strip->meterAt(m_meterPosition, channelCount(channel.format));
			// Only a slot with an instrument shows MIDI activity: an empty one receives MIDI that nothing plays.
			if (const auto instrument = m_instruments.find(channel.id);
				instrument != m_instruments.end() && instrument->second.channel->hasInstrument())
				sourceStrip->playsInstrument(instrument->second.channel);
			const auto sequencer = m_sequencers.find(channel.id);
			if (channel.type == TrackType::Instrument && sequencer != m_sequencers.end())
				sourceStrip->chasedWhenHeard({}, sequencer->second);
			// Another port of an external instrument's MIDI device gets its patch.
			if (channel.type == TrackType::Instrument)
				if (const std::string port = midiOutputPort(channel); !port.empty())
					sourceStrip->playsToPort(m_midi.outputSlot(port));
			if (channel.type == TrackType::Midi && sequencer != m_sequencers.end())
			{
				if (channel.output.kind == RenderTarget::Kind::Channel)
					sourceStrip->chaseFrom(sequencer->second->stripChase());
				// Every sequencer has the same chase settings (setChase).
				const std::vector<uint32_t> chaseKinds = channelChaseKinds(channel);
				std::vector<graph::ProcessEvent> kinds;
				kinds.reserve(chaseKinds.size());
				for (const uint32_t kind : chaseKinds)
					kinds.push_back(chaseKindEvent(kind));
				sourceStrip->chasedWhenHeard(std::move(kinds), sequencer->second);
				sourceStrip->playsProject(snapshot.opened);
				const ObjectId midiOutput = channel.output.kind == RenderTarget::Kind::Channel
					? snapshot.channels[static_cast<size_t>(channel.output.index)].id
					: 0;
				sourceStrip->playsMidiTrack(midiOutput);
				if (channel.type == TrackType::Midi)
					if (const auto sounds = m_soundPorts.find(channel.id); sounds != m_soundPorts.end())
						sourceStrip->playsSoundPorts(sounds->second);
			}
			if (const auto tap = m_renderTaps.find(channel.id); tap != m_renderTaps.end())
				(tap->second.point == RenderPoint::Source ? sourceStrip : fader)
					->tapRender(tap->second.tap, tap->second.point);

			// The send nodes come in the order of the channels and their sends, then those gliding out
			// (graph::describe).
			std::shared_ptr<PreFaderTap> tap;
			std::shared_ptr<PreFaderTap> post;
			std::shared_ptr<PreFaderTap> positions;
			std::shared_ptr<PreFaderTap> levels;
			const auto controls = [&levels, &sourceStrip]() -> const std::shared_ptr<PreFaderTap>&
			{
				if (!levels)
				{
					levels = std::make_shared<PreFaderTap>(static_cast<int>(g_sendControls));
					sourceStrip->tapSendLevels(levels);
				}
				return levels;
			};
			if (switchesDirectRoutes(channel))
				for (graph::NodeDesc& gate : desc.nodes)
					if (gate.kind == graph::NodeKind::DirectRoute && gate.object == channel.id)
						gate.processor = std::make_shared<DirectRouteSwitch>(controls(), gate.identity);
			const auto addSend = [&](size_t number, size_t slot, float gain, bool preFader, bool fromSilence,
									 bool on = false, const RenderSend* settings = nullptr,
									 ChannelFormat target = ChannelFormat::None)
			{
				if (!tap)
				{
					tap = std::make_shared<PreFaderTap>(channelCount(channel.format));
					fader->tapPreFader(tap, m_mutePreSends);
				}
				if (!post)
					post = fader->tapPostFader(channelCount(channel.format));
				if (!positions)
				{
					positions = std::make_shared<PreFaderTap>(static_cast<int>(g_pannerPositionChannels));
					fader->tapSendPans(positions);
				}
				controls();
				RenderSend& saved = state->sendPanners[number][slot].settings;
				if (settings != nullptr)
					saved = *settings;
				while (desc.nodes[sendNode].kind != graph::NodeKind::Send)
					++sendNode;
				auto strip = std::make_shared<SendStrip>(state, static_cast<int>(number), static_cast<int>(slot), gain,
					preFader ? tap : post, fromSilence, nullptr, on);
				strip->controls(tap, post, levels, !channel.quiet, settings == nullptr);
				strip->pan(saved,
					{saved.panner, saved.linkPan ? channel.stereoPanner : saved.stereo,
						saved.linkPan && channel.panBypass, snapshot.panLaw,
						saved.panner == Panner::Surround ? target : ChannelFormat::None, {}, {}, {}, {}, saved.speakers,
						false, nullptr, nullptr, nullptr},
					positions);
				desc.nodes[sendNode++].processor = std::move(strip);
			};
			// A send keeps the gain slot that has its destination. A new destination takes the other slot, which
			// isn't gliding out, and the send glides into it from silence once the channel played.
			struct NextSend
			{
				ObjectId destination = 0;
				uint32_t sideChainInput = 0;
				bool preFader = false;
			};
			std::array<std::array<NextSend, 2>, g_maxSends> next{}; // each slot's
			for (const GoingSend& send : going)
				if (send.node.channel == static_cast<int>(i))
				{
					const ChannelState::SendGain& gain = state->sends[send.number][send.slot];
					next[send.number][send.slot] = {gain.destination, gain.sideChainInput, gain.preFader};
				}
			const bool sameProject = state->sendsProject == snapshot.opened;
			for (const RenderSend& send : channel.sends)
			{
				const auto number = static_cast<size_t>(send.number);
				const ObjectId destination = sendDestination(snapshot, send);
				size_t slot = next[number][0].destination != 0 ? 1 : 0;
				bool fromSilence = state->played.load(std::memory_order_relaxed);
				for (size_t candidate = 0; candidate < 2; ++candidate)
					if (sameProject && state->sends[number][candidate].destination == destination &&
						state->sends[number][candidate].sideChainInput == send.sideChainInput)
					{
						slot = candidate;
						fromSilence = false;
					}
				// Mute Pre-Send when Mute (reference manual p. 1623) mutes pre-fader sends through the tap, which the
				// fader's mute scales, from the mute button as from mute automation.
				const ChannelFormat target = send.bus >= 0
					? snapshot.busses[static_cast<size_t>(send.bus)].format
					: snapshot.channels[static_cast<size_t>(send.destination)].format;
				addSend(number, slot, send.gain, send.preFader, fromSilence, send.on, &send, target);
				next[number][slot] = {destination, send.sideChainInput, send.preFader};
			}
			for (const GoingSend& send : going)
				if (send.node.channel == static_cast<int>(i))
				{
					const ChannelFormat target = send.node.bus >= 0
						? snapshot.busses[static_cast<size_t>(send.node.bus)].format
						: snapshot.channels[static_cast<size_t>(send.node.destination)].format;
					state->sendPanners[send.number][send.slot].settings.panner = send.node.panner;
					addSend(send.number, send.slot, 0.0f, send.node.preFader, false, false, nullptr, target);
				}
			for (const RenderCueSend& cue : channel.cueSends)
			{
				if (cue.preFader && !tap)
				{
					tap = std::make_shared<PreFaderTap>(channelCount(channel.format));
					fader->tapPreFader(tap, m_mutePreSends);
				}
				if (!cue.preFader && !post)
					post = fader->tapPostFader(channelCount(channel.format));
				while (sendNode < desc.nodes.size() && desc.nodes[sendNode].kind != graph::NodeKind::CueSend)
					++sendNode;
				if (sendNode >= desc.nodes.size())
					break;
				const ChannelFormat target = snapshot.busses[static_cast<size_t>(cue.destination)].format;
				// The cue send's format converter, where the channel is wider than its cue mix (#188, p. 831): its
				// downmix and the filters of its LFE low-pass and phase shift, built here and not on the audio thread.
				std::shared_ptr<const ConverterMatrix> cueConverter;
				if (cue.panner == Panner::Converter && target != ChannelFormat::None)
				{
					auto matrix = std::make_shared<ConverterMatrix>();
					matrix->inputs = static_cast<size_t>(std::max(channelCount(channel.format), 0));
					matrix->outputs = static_cast<size_t>(std::max(channelCount(target), 0));
					matrix->from = channel.format;
					matrix->sampleRate = snapshot.sampleRate;
					matrix->gains = formatConverterGains(
						channel.format, target, cue.converter, panGains(snapshot.panLaw, 0.0).first);
					matrix->filters.build(channel.format, snapshot.sampleRate, cue.converter.lfeLowPass,
						cue.converter.ltRt && cue.converter.ltRtPhaseShift && ltRtConversion(channel.format, target));
					cueConverter = std::move(matrix);
				}
				auto& cueState = state->cueSends[static_cast<size_t>(cue.slot)];
				if (cueConverter != nullptr)
				{
					if (!cueState.converter)
						cueState.converter = std::make_shared<downmix::FilterStates>();
					// The gains it glides from the last graph's, sized here so that the audio thread never
					// allocates them.
					prepareConverterGains(cueState.converterGains, cueConverter->gains);
				}
				auto cueStrip = std::make_shared<CueSendStrip>(state, static_cast<size_t>(cue.slot), cue.gain,
					cue.preFader ? tap : post, cue.panner, snapshot.panLaw, cue.pan, cue.surround,
					cue.panner == Panner::Surround ? target : ChannelFormat::None, cue.speakers, cueConverter, cue.on,
					!channel.quiet);
				// A cue send that is off plays its static gain, so only one that is on takes the controls: the
				// channel strip writes their curves for every block, and only a lane a send reads is worth that.
				if (cue.on)
					cueStrip->controls(controls());
				desc.nodes[sendNode++].processor = std::move(cueStrip);
			}
			// A side-chain source's node (#74), after the channel's sends, as graph::describe puts it: from the source
			// channel, whichever channel the slot is on. Its gain glides from the last graph's when it is the same
			// source, and in from silence otherwise. The slot's channel keeps the gain, by the slot's index there and
			// the source's index in it.
			const auto addSideChain =
				[&](ObjectId owner, const std::vector<RenderSideChainSource>& sources, size_t slotIndex)
			{
				const std::shared_ptr<ChannelState>& destinationState = states.at(owner);
				for (size_t sourceIndex = 0; sourceIndex < sources.size() && sourceIndex < g_maxSideChainSources;
					++sourceIndex)
				{
					const RenderSideChainSource& sideChain = sources[sourceIndex];
					if (sideChain.channel != static_cast<int>(i))
						continue;
					if (sideChain.preFader && !tap)
					{
						tap = std::make_shared<PreFaderTap>(channelCount(channel.format));
						fader->tapPreFader(tap, m_mutePreSends);
					}
					while (desc.nodes[sendNode].kind != graph::NodeKind::Send)
						++sendNode;
					const size_t index = (slotIndex * g_maxSideChainSources) + sourceIndex;
					ChannelState::SendGain& gainState = destinationState->sideChainSends[index];
					const bool fromSilence =
						gainState.destination != channel.id && state->played.load(std::memory_order_relaxed);
					gainState.destination = channel.id;
					desc.nodes[sendNode++].processor = std::make_shared<SideChainStrip>(
						destinationState, index, sideChain.gain, sideChain.preFader ? tap : nullptr, fromSilence);
				}
			};
			for (const RenderChannel& destination : snapshot.channels)
			{
				for (size_t slotIndex = 0; slotIndex < destination.slots.size(); ++slotIndex)
					addSideChain(destination.id, destination.slots[slotIndex].sideChain, slotIndex);
				if (destination.instrumentSlot)
					addSideChain(destination.id, destination.instrumentSlot->sideChain, g_maxSlots);
				// A modulator's side-chain sources (#187, pp. 1075-1076): the channel's own node gets them, at the port
				// of the modulator's place among the channel's; their gain state is past the slots' and the hosted
				// instrument's.
				for (size_t m = 0; m < destination.modulators.size() && m < g_maxModulators; ++m)
					addSideChain(destination.id, destination.modulators[m].sideChain, g_maxSlots + 1 + m);
				addSideChain(destination.id, destination.stripSideChain, ChannelState::g_stripSideChain);
			}
			for (const RenderBus& destination : snapshot.busses)
				for (size_t slotIndex = 0; slotIndex < destination.slots.size(); ++slotIndex)
					addSideChain(destination.id, destination.slots[slotIndex].sideChain, slotIndex);
			// PFL: the channel's listen node reads its pre-fader tap, like its pre-fader sends do.
			if (listenPreFader && listenChannels.count(channel.id) != 0)
			{
				if (!tap)
				{
					tap = std::make_shared<PreFaderTap>(channelCount(channel.format));
					fader->tapPreFader(tap, m_mutePreSends);
				}
				listenTaps[channel.id] = tap;
			}
			for (size_t number = 0; number < g_maxSends; ++number)
				for (size_t slot = 0; slot < 2; ++slot)
				{
					ChannelState::SendGain& gain = state->sends[number][slot];
					gain.destination = next[number][slot].destination;
					gain.sideChainInput = next[number][slot].sideChainInput;
					gain.preFader = next[number][slot].preFader;
				}
			state->sendsProject = snapshot.opened;
		}
		// The input and output busses' faders and meters (reference manual pp. 440, 468), with the VCA faders'
		// meters in the channel states.
		std::map<ObjectId, graph::NodeDesc*> busSources;
		std::map<ObjectId, graph::NodeDesc*> busFaders;
		for (graph::NodeDesc& node : desc.nodes)
			if (node.kind == graph::NodeKind::BusSource)
				busSources[node.object] = &node;
			else if (node.kind == graph::NodeKind::BusFader)
				busFaders[node.object] = &node;
		for (graph::NodeDesc& node : desc.nodes)
			if (node.kind == graph::NodeKind::VcaMeter || node.kind == graph::NodeKind::InputBus ||
				node.kind == graph::NodeKind::OutputBus)
			{
				const auto kept = m_channelStates.find(node.object);
				std::shared_ptr<ChannelState>& state = states[node.object]; // the busses' are there already
				if (!state)
					state = kept != m_channelStates.end() ? kept->second : std::make_shared<ChannelState>();
				if (node.kind == graph::NodeKind::VcaMeter)
				{
					node.processor = std::make_shared<MeterStrip>(state);
					continue;
				}
				const auto bus = std::find_if(snapshot.busses.begin(), snapshot.busses.end(),
					[&node](const RenderBus& candidate) { return candidate.id == node.object; });
				if (state->busProject != snapshot.opened)
					state->busGraphCapture = false;
				state->busProject = snapshot.opened;
				if (bus != snapshot.busses.end() &&
					(bus->volume != 0.0 || !(bus->sections == ChannelSections{}) || !bus->automation.empty() ||
						!bus->slots.empty()))
					state->busGraphCapture = true;
				// The sections' settings and lanes play as a channel's strip's do (#2339); a pre gain or fader set to
				// another value glides there, and the limiter's look-ahead counts while it is on or a lane could
				// turn it on.
				const RenderBus none;
				const RenderBus& renderBus = bus != snapshot.busses.end() ? *bus : none;
				std::unique_ptr<ChannelAutomation> automation = busAutomation(renderBus, snapshot.maxVolume);
				if (kept != m_channelStates.end())
					for (PlayedLane& lane : automation->lanes)
						for (const PlayedLane& old : state->automation.latest().lanes)
							lane.smooth = lane.smooth ||
								(lane.glides() && lane.target == old.target && lane.points.empty() &&
									old.points.empty() && lane.staticValue != old.staticValue);
				if (kept == m_channelStates.end() || !automation->sameContent(state->automation.latest()))
				{
					automation->generation = m_generation;
					state->automation.setAutomation(std::move(automation), m_blocks);
				}
				const bool lookAhead = renderBus.sections.limiter.on ||
					std::any_of(renderBus.automation.begin(), renderBus.automation.end(),
						[](const RenderAutomationLane& lane)
						{
							return lane.target ==
								AutomationTarget{AutomationTargetType::Strip, StripParameter::LimiterOn, 0, 0, 0};
						});
				const auto source = busSources.find(node.object);
				if (source == busSources.end())
				{
					node.processor = std::make_shared<BusStrip>(state, lookAhead, m_meterPosition);
					continue;
				}
				// Plugin slots (#2911), as on a channel: the source node plays the automation, the slot nodes give
				// their plugins theirs, and the fader is after the pre-fader ones.
				std::vector<const void*> plugins;
				std::vector<ObjectId> slotIds;
				for (size_t index = 0; index < renderBus.slots.size(); ++index)
				{
					graph::NodeDesc& slot = desc.nodes[slotNodes.at(renderBus.slots[index].id)];
					plugins.push_back(slot.processor.get());
					slotIds.push_back(renderBus.slots[index].id);
					if (slot.processor)
						slot.processor =
							std::make_shared<SlotStrip>(state, slot.processor, static_cast<uint8_t>(index));
				}
				source->second->processor = std::make_shared<BusStrip>(
					state, false, m_meterPosition, StripPart::Source, std::move(plugins), std::move(slotIds));
				const auto strip = std::make_shared<BusStrip>(state, lookAhead, m_meterPosition, StripPart::Fader);
				const auto fader = busFaders.find(node.object);
				(fader != busFaders.end() ? *fader->second : node).processor = strip;
				// The meter shows the bus's output, after the post-fader slots too.
				if (fader != busFaders.end() && m_meterPosition == MeterPosition::PostPanner)
				{
					strip->leaveMeter();
					node.processor = std::make_shared<MeterStrip>(state);
				}
			}
		for (graph::NodeDesc& node : desc.nodes)
			if (node.kind == graph::NodeKind::Listen)
			{
				const auto channel = std::find_if(snapshot.channels.begin(), snapshot.channels.end(),
					[&node](const RenderChannel& candidate) { return candidate.id == node.object; });
				const auto tap = listenTaps.find(node.object);
				node.processor = std::make_shared<ListenStrip>(states.at(node.object),
					channel != snapshot.channels.end() && channel->listen,
					tap != listenTaps.end() ? tap->second : nullptr);
			}
		// The strips keep their sections across graph rebuilds, and the setting reaches them here, off the audio
		// thread (audio.eqTransition).
		for (const auto& state : states)
			state.second->sections.setTransition(
				m_eqQuick ? dsp::Equalizer::Transition::Quick : dsp::Equalizer::Transition::Soft);
		const std::scoped_lock lock(m_channelStatesMutex); // readMeters; the old states go after it unlocks
		m_channelStates.swap(states);
	}

	const metronome::MetronomeSettings& AudioEngine::clickSettings(const RenderSnapshot& snapshot) const
	{
		return m_clickAudition ? m_clickDraft : snapshot.metronome;
	}

	void AudioEngine::auditionClick(std::optional<metronome::MetronomeSettings> settings)
	{
		const RenderSnapshot& snapshot = m_snapshots.latest();
		const auto route = [](const metronome::MetronomeSettings& click)
		{ return std::make_tuple(click.audio, click.outputs, click.midi, click.destination, click.port); };
		const auto before = route(clickSettings(snapshot));
		if (settings.has_value())
		{
			if (!m_device)
				throw CommandError("there is no audio device; set one with audio.setDevice");
			if (!m_clickAudition)
			{
				++m_clickAuditionSerial;
				const time::Ticks at = snapshot.tempo.toTicks(m_transport.position(), snapshot.sampleRate);
				m_clickTimeline = {
					snapshot.tempo.bpmAt(at), snapshot.signatures.signatureAt(at), m_device->format().sampleRate};
			}
			m_clickDraft = std::move(settings.value());
			// The snapshot resolves the project's default output; the draft needs the same resolution.
			auto& outputs = m_clickDraft.outputs;
			outputs.erase(std::remove_if(outputs.begin(), outputs.end(),
							  [&snapshot](ObjectId id)
							  {
								  return std::none_of(snapshot.busses.begin(), snapshot.busses.end(),
									  [id](const RenderBus& bus)
									  { return bus.id == id && bus.direction == BusDirection::Output; });
							  }),
				outputs.end());
			if (outputs.empty())
				for (const RenderBus& bus : snapshot.busses)
					if (bus.mainMix)
						outputs.push_back(bus.id);
		}
		m_clickAudition = settings.has_value();
		m_clickSource.reset();
		if (m_device)
		{
			if (route(clickSettings(snapshot)) == before)
				configureClick(snapshot); // level and sound edits publish only the click, not a new project graph
			else
				rebuild();
		}
		if (m_engine != nullptr)
			m_engine->broadcast("metronome.auditionChanged", {{"enabled", m_clickAudition}});
	}

	void AudioEngine::configureClick(const RenderSnapshot& snapshot)
	{
		const metronome::MetronomeSettings& settings = clickSettings(snapshot);
		const double deviceRate = m_device->format().sampleRate;
		std::array<metronome::SoundLibrary::Stamp, metronome::g_accents> samples;
		if (settings.sounds == metronome::Sounds::Samples)
			for (size_t accent = 0; accent < samples.size(); ++accent)
				if (!settings.samples[accent].path.empty())
					samples[accent] = metronome::SoundLibrary::stamp(settings.samples[accent].path);
		bool same = false;
		if (m_clickSource.has_value())
		{
			const ClickSource& source = m_clickSource.value();
			same = source.settings == settings && source.tempo == snapshot.tempo &&
				source.signatures == snapshot.signatures && source.projectRate == snapshot.sampleRate &&
				source.deviceRate == deviceRate && source.samples == samples;
		}
		if (!same)
		{
			m_metronome->setConfig(
				metronome::compile(settings, snapshot.tempo, snapshot.signatures, snapshot.sampleRate, deviceRate,
					m_clickSounds, m_clickAudition ? m_clickAuditionSerial : 0, m_clickTimeline));
			m_clickSource =
				ClickSource{settings, snapshot.tempo, snapshot.signatures, snapshot.sampleRate, deviceRate, samples};
		}
	}

	// Returns the click bus's node in the graph: the metronome's click, delayed like the device's output busses,
	// for the control room to read after process.
	int AudioEngine::attachMetronome(const RenderSnapshot& snapshot, graph::GraphDesc& desc, uint64_t generation)
	{
		// Always there, so the metronome switch (transport.set metronome) clicks without a rebuild.
		configureClick(snapshot);
		const metronome::MetronomeSettings& settings = clickSettings(snapshot);

		// After every other node, so busses add the click last. Outputs and destinations that are gone are left out.
		const int node = static_cast<int>(desc.nodes.size());
		std::map<ObjectId, int> outputs; // each bus's first node: its source node, which comes later, if it has slots
		int destination = -1;
		for (size_t i = 0; i < desc.nodes.size(); ++i)
		{
			const graph::NodeDesc& other = desc.nodes[i];
			if ((other.kind == graph::NodeKind::OutputBus || other.kind == graph::NodeKind::BusSource) &&
				std::find(settings.outputs.begin(), settings.outputs.end(), other.object) != settings.outputs.end())
			{
				outputs[other.object] = static_cast<int>(i);
			}
			else if (other.kind == graph::NodeKind::Channel && settings.destination != 0 &&
				other.object == settings.destination && m_instruments.count(other.object) != 0)
			{
				destination = static_cast<int>(i);
			}
		}
		graph::NodeDesc click;
		click.kind = graph::NodeKind::Builtin;
		click.format = ChannelFormat::Mono;
		click.processor = m_metronome;
		desc.nodes.push_back(std::move(click));
		m_clickNode = node;
		if (settings.audio)
			for (const auto& [bus, output] : outputs)
				desc.audio.push_back({node, output});
		if (settings.midi && destination >= 0)
			desc.events.push_back({node, destination});
		// The control room reads the click from its own bus node, which the graph lines up with the device's
		// output busses: with latency in the project, the click is as late as the mix the performers play to.
		graph::NodeDesc clickBus;
		clickBus.kind = graph::NodeKind::ClickBus;
		clickBus.format = ChannelFormat::Mono;
		clickBus.toDevice = true;
		const int bus = static_cast<int>(desc.nodes.size());
		desc.nodes.push_back(std::move(clickBus));
		desc.audio.push_back({node, bus});

		// A note the MIDI click started where it no longer plays ends there, as a MIDI track's that leaves (#747).
		const auto instrument =
			settings.midi && destination >= 0 ? m_instruments.find(settings.destination) : m_instruments.end();
		const std::shared_ptr<InstrumentChannel> channel =
			instrument != m_instruments.end() ? instrument->second.channel : nullptr;
		if (m_clickChannel && channel != m_clickChannel)
			m_releases.push_back(
				{m_clickInstrument, 0, m_clickChannel, nullptr, nullptr, m_metronome, 0, generation, nullptr, 0});
		m_clickInstrument = channel ? settings.destination : 0;
		m_clickChannel = channel;
		return bus;
	}

	namespace
	{
		// The tracks that direct monitoring is for: groups aren't on the device, so what plays into one is
		// monitored through the graph, and so is a track with mute automation, which the device can't follow.
		bool monitoredDirectly(const RenderChannel& channel, const RenderSnapshot& snapshot)
		{
			if (channel.output.kind != RenderTarget::Kind::Bus)
				return false;
			int bus = channel.output.index;
			while (snapshot.busses[static_cast<size_t>(bus)].parent >= 0)
				bus = snapshot.busses[static_cast<size_t>(bus)].parent;
			if (const RenderBus& output = snapshot.busses[static_cast<size_t>(bus)];
				output.directRouting.actives != 1 || automatesDirectRoutes(output.automation))
				return false; // hardware monitoring cannot follow switched or summed output-bus destinations
			const bool mainOnly = channel.outputs.empty()
				? channel.output.kind == RenderTarget::Kind::Bus
				: channel.outputs.size() == 1 && channel.outputs.front().kind == RenderTarget::Kind::Bus &&
					channel.outputs.front().index == channel.output.index;
			const bool roomInput = channel.controlRoomInput.kind != ControlRoomInput::Kind::None;
			for (int inputBus = channel.input; inputBus >= 0;
				inputBus = snapshot.busses[static_cast<size_t>(inputBus)].parent)
				if (!snapshot.busses[static_cast<size_t>(inputBus)].slots.empty())
					return false; // an input bus with inserts is monitored through the graph
			return channel.type == TrackType::Audio && (channel.input >= 0 || roomInput) &&
				channel.output.kind == RenderTarget::Kind::Bus && mainOnly && !switchesDirectRoutes(channel) &&
				std::none_of(channel.automation.begin(), channel.automation.end(),
					[](const RenderAutomationLane& lane) { return lane.target.type == AutomationTargetType::Mute; });
		}

		// A plugin's reported parameters as plugin.parameters takes them.
		Json reportedParametersJson(const std::vector<plugins::PluginParameter>& parameters)
		{
			Json list = Json::array();
			for (const plugins::PluginParameter& parameter : parameters)
			{
				Json entry = {{"id", parameter.info.id}, {"name", parameter.info.name},
					{"module", parameter.info.module}, {"unit", parameter.info.unit},
					{"minimum", parameter.info.minimum}, {"maximum", parameter.info.maximum},
					{"default", parameter.info.defaultValue}, {"stepCount", parameter.info.stepCount},
					{"stepped", (parameter.info.flags & plugin::ParamInfo::Stepped) != 0},
					{"automatable", (parameter.info.flags & plugin::ParamInfo::Automatable) != 0},
					{"hidden", (parameter.info.flags & plugin::ParamInfo::Hidden) != 0},
					{"readOnly", (parameter.info.flags & plugin::ParamInfo::ReadOnly) != 0},
					{"file", (parameter.info.flags & plugin::ParamInfo::File) != 0}, {"value", parameter.value},
					{"interpolated", parameter.interpolates}, {"changed", parameter.changed}};
				if (parameter.known)
					entry["set"] = parameter.set ? Json(*parameter.set) : Json(nullptr);
				list.push_back(std::move(entry));
			}
			return list;
		}
	}

	void AudioEngine::monitorDirectly(
		const RenderSnapshot& snapshot, graph::GraphDesc& desc, const std::vector<std::vector<int>>& ports)
	{
		for (const RenderChannel& channel : snapshot.channels)
		{
			if (!monitoredDirectly(channel, snapshot))
				continue;
			const int node = sourceNode(channel.id);
			const int from = channel.input >= 0 ? channel.input : roomInputNode(desc, channel.id);
			desc.audio.erase(
				std::remove_if(desc.audio.begin(), desc.audio.end(), [from, node](const graph::Connection& connection)
					{ return connection.from == from && connection.to == node; }),
				desc.audio.end());
		}
		routeDirectly(snapshot, ports);
	}

	void AudioEngine::routeDirectly(const RenderSnapshot& snapshot, const std::vector<std::vector<int>>& ports)
	{
		// Each input port plays on one output, the first monitoring track's that uses it; a mono input on a wider bus
		// is panned to the bus's first port and the one after it, other inputs play on the port of the same channel.
		std::map<int, audio::InputMonitor> monitors;
		for (const RenderChannel& channel : snapshot.channels)
		{
			const Monitoring monitoring{channel.monitor, channel.recordEnable, m_autoMonitoring};
			if (!monitoredDirectly(channel, snapshot) || channel.silent ||
				!monitoring.active(m_transport.playing(), m_transport.recording()))
				continue;
			std::vector<int> inputs;
			if (channel.input >= 0)
			{
				inputs = ports[static_cast<size_t>(channel.input)];
				if (channel.busChannel >= 0) // a mono track that takes one channel of the bus
					inputs = {inputs.at(static_cast<size_t>(channel.busChannel))};
			}
			else
			{
				ChannelFormat format = ChannelFormat::None;
				m_controlRoom.input(channel.controlRoomInput, m_inputPorts, format, inputs);
			}
			const std::vector<int>& outputs = ports[static_cast<size_t>(channel.output.index)];
			const bool panned = inputs.size() == 1 && outputs.size() > 1;
			for (size_t c = 0; c < inputs.size() && !outputs.empty(); ++c)
			{
				const int output = outputs[std::min(c, outputs.size() - 1)];
				if (inputs[c] >= 0 && output >= 0 && monitors.count(inputs[c]) == 0)
					monitors[inputs[c]] = {inputs[c], output, true, channel.volume, panned ? channel.pan : -1.0};
			}
		}

		// Those that stop first, as an input may move to another output.
		for (const auto& [input, monitor] : m_monitors)
			if (monitors.count(input) == 0)
				m_device->monitorInput({monitor.input, monitor.output, false, monitor.gain, monitor.pan});
		for (const auto& [input, monitor] : monitors)
		{
			const auto old = m_monitors.find(input);
			if (old == m_monitors.end() || old->second.output != monitor.output || old->second.gain != monitor.gain ||
				old->second.pan != monitor.pan)
				m_device->monitorInput(monitor);
		}
		m_monitors = std::move(monitors);
	}

	void AudioEngine::stopMonitoringDirectly()
	{
		for (const auto& [input, monitor] : m_monitors)
			m_device->monitorInput({monitor.input, monitor.output, false, monitor.gain, monitor.pan});
		m_monitors.clear();
	}

	std::vector<AudioEngine::Release> AudioEngine::releases(const graph::CompiledGraph& graph)
	{
		// Done once the audio thread started a program that has them; not needed if the instrument is gone or
		// replaced, or the MIDI track, send or click came back.
		const uint64_t started = m_started.load(std::memory_order_acquire);
		const auto done = [this, started](const PendingRelease& pending)
		{
			const auto instrument = m_instruments.find(pending.instrument);
			if (pending.generation <= started || instrument == m_instruments.end() ||
				instrument->second.channel != pending.channel)
				return true;
			if (pending.departedSend)
				return instrument->second.sends.count({pending.source, pending.sendSlot}) != 0;
			if (pending.departedSound)
				return instrument->second.soundTaps.count({pending.source, pending.soundOutput}) != 0;
			if (pending.departedClick)
				return m_clickChannel == pending.channel;
			return instrument->second.sources.count(pending.source) != 0;
		};
		m_releases.erase(std::remove_if(m_releases.begin(), m_releases.end(), done), m_releases.end());

		std::vector<Release> result;
		result.reserve(m_releases.size());
		for (const PendingRelease& pending : m_releases)
		{
			Release release{pending.channel, pending.departed, pending.departedSend, pending.departedClick, {}, {}, {},
				nullptr, {}};
			release.departedSound = pending.departedSound;
			release.delivered = pending.delivered;
			const Instrument& instrument = m_instruments.at(pending.instrument);
			for (const ObjectId source : instrument.sources)
			{
				release.staying.push_back(m_sequencers.at(source));
				release.passed.push_back(graph.routedMidiNotes(source, pending.instrument));
			}
			for (const auto& entry : instrument.sends)
				release.stayingSends.push_back(entry.second);
			for (const auto& entry : instrument.soundTaps)
				release.stayingSounds.push_back(entry.second);
			result.push_back(std::move(release));
		}
		return result;
	}

	void AudioEngine::sendToPorts(const Program& program, const graph::TransportBlock& transport, HostTime portTime,
		double sampleRate, const HardwareRender* hardware) noexcept
	{
		const auto taken = [hardware](int slot) noexcept { return hardware != nullptr && hardware->plays(slot); };
		const auto eventsOf = [&program](const PortOutput& port) noexcept -> const graph::EventBuffer&
		{ return port.sounds ? port.sounds->events : program.graph.eventsOut(port.node); };
		for (const PortControls& port : program.portControls)
		{
			if (taken(port.slot))
				continue;
			if (port.mpe->takeSetup())
			{
				MidiPorts::HeldNotes none; // the resets are no notes
				port.reset->rest();
				m_midi.send(port.slot, port.reset->resets(), portTime, sampleRate, none);
				for (const size_t index : port.outputs)
					m_midi.release(port.slot, *program.midiOutputs[index].held, {}, portTime);
			}
			m_midi.followMpe(port.slot, *port.mpe, portTime);
			if (port.outputs.empty())
				continue;
			m_portEvents.clear();
			ControlBits live{};
			for (const std::shared_ptr<MidiSequencer>& source : port.sources)
				source->liveControls()->addTo(live, true);
			// In an MPE zone all of them share its manager channel.
			if (port.mpe->on())
				for (uint16_t& bits : live)
				{
					uint32_t managers = 0;
					for (uint8_t channel = 0; channel < 16; ++channel)
						if ((bits & (1U << channel)) != 0)
							managers |= 1U << port.mpe->controlChannel(channel);
					bits = static_cast<uint16_t>(managers);
				}
			for (const size_t index : port.outputs)
			{
				const PortOutput& output = program.midiOutputs[index];
				m_portEvents.nextSource();
				for (graph::ProcessEvent event : eventsOf(output))
					if ((!output.sounds || event.output == output.output) &&
						(controlIndex(event) >= 0 || resetsControls(event)))
					{
						event.channel = port.mpe->controlChannel(event.channel);
						m_portEvents.add(event);
					}
			}
			port.reset->follow(
				m_portEvents, transport, live, !port.sources.empty() && port.sources.front()->keepsControls());
		}
		// The ports with an MPE zone get all that plays to them at once, as its notes share the zone's channels.
		for (const PortControls& port : program.portControls)
		{
			if (!port.mpe->on() || taken(port.slot))
				continue;
			std::vector<midi::MpeOutput::Source>& sources = *port.mpeSources;
			sources.clear(); // room for them all is reserved
			for (const size_t index : port.outputs)
			{
				const PortOutput& output = program.midiOutputs[index];
				sources.push_back({&eventsOf(output), output.held.get(),
					output.sounds ? static_cast<int64_t>(output.output) : -1, 0});
			}
			// Without outputs just the note-offs that had no room are left to play.
			if (!port.outputs.empty())
				sources.push_back({&port.reset->resets(), port.reset.get(), -1, 0});
			m_midi.sendMpe(port.slot, *port.mpe, sources, portTime, sampleRate);
		}
		// In the order of the channels, so that the ports get the same for any number of threads. The resets go with
		// the port's last output, as a port without a schedule of its own sends messages in the order they come.
		for (size_t i = 0; i < program.midiOutputs.size(); ++i)
		{
			const PortOutput& output = program.midiOutputs[i];
			if (output.mpe->on() || taken(output.slot))
				continue;
			const graph::EventBuffer* events = &eventsOf(output);
			for (const PortControls& port : program.portControls)
				if (!port.outputs.empty() && port.outputs.back() == i && !port.reset->resets().empty())
				{
					m_portEvents.clear();
					m_portEvents.merge(*events);
					port.reset->addTo(m_portEvents, output.sounds ? output.output : 0);
					events = &m_portEvents;
				}
			m_midi.send(output.slot, *events, portTime, sampleRate, *output.held,
				output.sounds ? static_cast<int64_t>(output.output) : -1, output.send);
		}
	}

	void AudioEngine::process(const audio::DeviceBlock& block) noexcept
	{
		const auto start = std::chrono::steady_clock::now();
		if (m_resetPerformance.exchange(false, std::memory_order_acq_rel))
			m_meter.reset();
		const double blockSeconds = block.frames / m_device->format().sampleRate;
		const double jitter =
			m_meter.started(std::chrono::duration<double>(start.time_since_epoch()).count(), blockSeconds);
		// While prefetch threads have the graph, a new one, and the voices of a new cue, wait for a moment when none of
		// them is at work: the block plays on with the old ones otherwise.
		const bool shared = m_prefetch->attached();
		const bool news = shared && (m_programs->stale() || m_playback.stale());
		const bool renew = !shared || (news && m_prefetch->pause());
		const Program& program = renew ? m_programs->acquire() : *m_programs->held();
		if (m_programTaken) // a test's (renderAcrossNextGraph)
			m_programTaken();
		const double deviceRate = m_device->format().sampleRate;
		// MIDI output goes out one output latency ahead, to sound with the audio of its frames. The one of a render
		// through external hardware leaves with the live device's blocks, which add it then.
		const auto ahead =
			static_cast<HostTime>(std::llround(m_outputLatency.load(std::memory_order_relaxed) * 1e9 / deviceRate));
		const HostTime portTime = m_hardware ? m_hardware->timeOf(block.position) : block.time + ahead;
		// A render has the external hardware: the project's is silent meanwhile.
		HardwareRender* const hardware = m_hardwareAccess.render.load(std::memory_order_acquire);
		if (program.generation != m_running)
		{
			m_running = program.generation;
			for (const PortOutput& release : program.portReleases)
			{
				MidiPorts::HeldNotes staying;
				for (const PortOutput& output : program.midiOutputs)
					if (output.slot == release.slot)
						staying |= *output.held;
				m_midi.release(release.slot, *release.held, staying, portTime);
				m_midi.releaseMpe(release.slot, *release.mpe, release.held.get(), portTime);
			}
			for (const Release& release : program.releases)
				if (release.departedSend)
					release.channel->releaseNotesOf(*release.departedSend, release.staying, release.stayingSends,
						release.passed, release.stayingSounds);
				else if (release.departedSound)
					release.channel->releaseNotesOf(*release.departedSound, release.staying, release.stayingSends,
						release.passed, release.stayingSounds);
				else if (release.departedClick)
					release.channel->releaseNotesOf(*release.departedClick, release.staying, release.stayingSends,
						release.passed, release.stayingSounds);
				else
					release.channel->releaseNotesOf(*release.departed, release.staying, release.stayingSends,
						release.passed, release.stayingSounds, release.delivered);
			for (size_t i = 0; i < program.sequencers.size(); ++i)
				program.sequencers[i].second->playOn(program.destinations[i]);
			m_started.store(program.generation, std::memory_order_release);
			if (m_slots)
				m_slots->wake(); // plugins that left the graph can go: a semaphore release, which never blocks
		}
		const audio::DeviceFormat& format = m_device->format();
		m_midiInput.clear();
		for (audio::MidiBuffer& buffer : m_padOutput)
			buffer.clear();
		m_portInputs.hashes = program.ports;
		for (graph::EventBuffer& buffer : m_portInputs.events)
			buffer.clear();
		m_midi.take(block, format.sampleRate, m_midiInput, m_padOutput, program.chordPadKeys, m_portInputs);
		m_midi.notesPlayed(m_midiInput, m_padOutput); // for the key editors' step and MIDI input (#2154)
		const size_t bytes = block.frames * sizeof(float);
		for (const BusLink& link : program.inputs)
		{
			float* const* bus = program.graph.audio(link.node);
			for (size_t c = 0; c < link.ports.size(); ++c)
			{
				const int port = link.ports[c];
				if (port >= 0 && port < format.inputChannels)
					std::memcpy(bus[c], block.inputs[port], bytes);
				else
					std::memset(bus[c], 0, bytes);
			}
		}
		// The tracks' inputs from the control room, through the channel's input gain and phase, which glide over
		// the block as the control room's own gains do: the take and the monitoring hear them (p. 522).
		for (const RoomInput& link : program.roomInputs)
		{
			float* const* node = program.graph.audio(link.node);
			const int channels = program.graph.outputChannels(link.node);
			const float to = m_controlRoom.inputControl(link.channel);
			const float from = link.gain;
			link.gain = to;
			for (int c = 0; c < channels; ++c)
			{
				const int port =
					link.ports.empty() ? -1 : link.ports[std::min(static_cast<size_t>(c), link.ports.size() - 1)];
				if (port < 0 || port >= format.inputChannels)
				{
					std::memset(node[c], 0, bytes);
					continue;
				}
				if (from == 1.0f && to == 1.0f)
				{
					std::memcpy(node[c], block.inputs[port], bytes);
					continue;
				}
				const float step = block.frames != 0 ? (to - from) / static_cast<float>(block.frames) : 0.0f;
				float gain = from;
				const float* const in = block.inputs[port];
				for (uint32_t i = 0; i < block.frames; ++i)
				{
					node[c][i] = in[i] * gain;
					gain += step;
				}
			}
		}
		m_playback.beginBlock(renew);
		const ArrangerPlan* const arranger = m_linear ? nullptr : program.arranger.get();
		m_sync.follow(m_midi.timecode(), block.inputs, format.inputChannels, format.sampleRate,
			static_cast<int64_t>(block.position), block.frames, m_inputLatency.load(std::memory_order_relaxed),
			m_outputLatency.load(std::memory_order_relaxed), m_transport, program.sampleRate, program.frameRate,
			program.startTime, arranger);
		if (!m_offline)
			m_link.process(block, format.sampleRate, m_outputLatency.load(std::memory_order_relaxed), m_transport,
				program.tempo, program.signatures, program.sampleRate, arranger, program.generation,
				m_sync.following());
		graph::TransportBlock transport = m_transport.advance(block.frames, arranger, program.generation);
		followFaderWrites(transport);
		const bool midiPlaying = transport.playing || transport.countInFrames != 0;
		const bool reset = m_midiReset.exchange(false, std::memory_order_acq_rel);
		const uint64_t stops = m_transport.stoppedRequests();
		const bool stopped = (stops != m_midiStopRequests || (m_midiWasPlaying && !midiPlaying)) &&
			m_midiResetOnStop.load(std::memory_order_relaxed);
		m_midiStopRequests = stops;
		m_midiWasPlaying = midiPlaying;
		if (reset || stopped)
		{
			if (stopped)
				m_midi.queueReset(portTime, hardware != nullptr ? &hardware->midiSlots() : nullptr);
			// Chains apply the reset when they restart in the device's block and are claimed, as a prefetch thread
			// may take the flags here on a block that is thrown away (#3209).
			program.graph.requestMidiReset();
			for (const auto& entry : program.sequencers)
				if (program.aheadChannels.count(entry.first) != 0)
					entry.second->requestReset(); // the prefetch thread resets it in its next block
				else
					(*entry.second).reset();
			for (const auto& entry : program.instruments)
				(*entry.second).reset();
			for (const auto& tap : program.midiSendTaps)
				tap->forget();
			for (const auto& tap : program.soundTaps)
				tap->forget();
			for (const auto& state : program.midiStates)
			{
				state->automation.midiReset();
				state->midiHeld.fill(false);
				state->midiRoutedHeld.clear();
				state->midiPedals = {};
				state->midiDropped.clear();
				state->midiVelocity.fill(0);
				state->midiVelocities.fill(0);
			}
			for (const PortOutput& port : program.midiOutputs)
				m_midi.release(port.slot, *port.held, {}, portTime);
			for (const PortControls& port : program.portControls)
			{
				if (!port.outputs.empty())
					port.reset->clear();
				port.mpe->midiReset();
			}
		}
		if (hardware != nullptr && !hardware->started())
		{
			hardware->resetMidi(m_midi, portTime);
			for (const PortOutput& port : program.midiOutputs)
				if (hardware->plays(port.slot))
					m_midi.release(port.slot, *port.held, {}, portTime);
			for (const PortControls& port : program.portControls)
				if (hardware->plays(port.slot))
				{
					port.reset->clear();
					port.mpe->midiReset();
				}
		}
		m_played.add(block.position, block.frames, transport);
		captureInput(block);
		m_tap.deliver(block.position, block.frames, transport.position, program.sequencers);
		MidiTap::thru(m_midiInput, m_portInputs, program.sequencers, program.thru, transport.position);
		// Snap Playback to Musical Grid: the pads' note-ons wait for the next grid position while playing (#1089).
		const int64_t snap = program.chordPadKeys.snapTicks;
		// The pattern player mode plays the pattern at the tempo where the transport is (#1089).
		const double ticksPerFrame =
			program.tempo.bpmAt(program.tempo.toTicks(transport.position, program.sampleRate)) / 60.0 *
			static_cast<double>(time::g_ticksPerQuarter) / program.sampleRate;
		// Placed by the block's segments, after a cycle's jump inside it too (#1447).
		const bool rolling = transport.playing && transport.countInFrames == 0 && transport.segmentCount > 0;
		const graph::TransportSegment whole{0, block.frames, transport.position, false};
		for (size_t player = 0; player < m_padOutput.size(); ++player)
		{
			m_padSnap.at(player).process(m_padOutput.at(player), snap > 0, rolling,
				rolling ? transport.segments : &whole, rolling ? transport.segmentCount : 1, block.frames,
				[&program, snap](int64_t sample)
				{
					const time::Ticks ticks = program.tempo.toTicks(sample, program.sampleRate);
					const time::Ticks grid = ((ticks + snap - 1) / snap) * snap;
					return program.tempo.toSamples(grid, program.sampleRate);
				});
			m_padPattern.at(player).process(
				m_padOutput.at(player), program.chordPadKeys.pattern, block.frames, ticksPerFrame);
			MidiTap::thru(m_padOutput.at(player), program.sequencers, program.padThru.at(player), transport.position);
		}
		transport.tempo = program.tempo.bpmAt(program.tempo.toTicks(transport.position, program.sampleRate));
		transport.tempoMap = &program.tempo;
		transport.generation = program.generation;
		const float* const* const returns = m_hardware ? m_hardware->inputs() : block.inputs;
		int returnPorts = m_hardware ? static_cast<int>(m_hardware->setup().inputPorts.size()) : format.inputChannels;
		if (hardware != nullptr)
			returnPorts = 0;
		for (ExternalEffect* effect : program.externalSlots)
			effect->setInputs(returns, returnPorts);
		for (ExternalInstrument* instrument : program.externalInstruments)
			instrument->setInputs(returns, returnPorts);
		m_prefetch->begin(program.graph, transport, block.frames, program.sampleRate);
		program.graph.process(block.frames, transport, m_workers.get());
		// Where external sync or Ableton Link may move playback, nothing runs ahead.
		const bool followed = m_sync.following() || m_link.enabled();
		m_prefetch->end(program.graph, block.frames, transport, m_transport.positionNow(),
			followed ? 0 : m_transport.steadyFrames(arranger), renew || !news);
		captureControllerAutomation(block, program, transport);
		sendToPorts(program, transport, portTime, format.sampleRate, hardware);
		// A render through the external hardware clocks and timecodes the destinations itself meanwhile (#3334).
		if (hardware != nullptr)
			m_sync.handOverToRender(m_midi, portTime, format.sampleRate);
		else
			m_sync.process(transport, block.frames, program.tempo, program.sampleRate, program.frameRate,
				program.startTime, m_midi, portTime, format.sampleRate);
		// What the graph fed the tracks that record a channel or an output bus, after their faders, which the recorder
		// copies in this block: the graph plays them before those tracks, as their input's connections say.
		for (size_t s = 0; s < program.recordSources.size(); ++s)
		{
			const GraphFeed& feed = program.recordSources[s];
			m_recordGraph[s] = feed.node >= 0 && feed.channel < program.graph.outputChannels(feed.node)
				? program.graph.audio(feed.node)[feed.channel]
				: nullptr;
		}
		// After the graph: the MIDI inserts above the divider played the input there, with their automation, before
		// it is recorded (MidiSequencer::process).
		m_recorder.process(block, m_played, m_recordOffset.load(std::memory_order_relaxed), program.recordingSequencers,
			m_midiInput, m_recordGraph.data(), program.recordSources.size(), program.recordInputs,
			&program.recordLatencies, m_midiLatency.load(std::memory_order_relaxed), program.recordInputDelay);
		m_tap.capture(block.position, program.capturedInstruments);
		m_playback.endBlock(m_prefetch->attached());
		output(block, program);
		if (hardware != nullptr)
			processHardware(*hardware, block, portTime);
		else
			processExternalSends(block, program);
		outputMonitoring(block, program);
		if (program.controlRoom)
			m_controlRoom.process(block, *program.controlRoom,
				{program.graph, program.monitorAudio.data(), static_cast<int>(program.monitorAudio.size()),
					program.listening ? program.listen.dim : 1.0f, transport.playing, transport.recording,
					program.controlRoom->clickNode, format.sampleRate, program.auditionAudio.data(),
					static_cast<int>(program.auditionAudio.size())});
		m_preview.process(block.outputs, format.outputChannels, block.frames, format.sampleRate);
		meterMainMix(block, program, transport.playing);

		const std::chrono::duration<double> busy = std::chrono::steady_clock::now() - start;
		std::array<double, PerformanceData::g_maxThreads> threads{};
		const size_t count = std::min(m_workers ? m_workers->workers() + 1 : size_t{1}, threads.size());
		for (size_t t = 0; t < count; ++t)
			threads[t] = static_cast<double>(program.graph.busyNanoseconds(t)) * 1e-9;
		m_meter.cycle(busy.count(), blockSeconds, threads.data(), count);
		// What the prefetch threads did since the last block (#3209).
		const size_t aheadCount = std::min(m_prefetch->threads(), threads.size());
		for (size_t t = 0; t < aheadCount; ++t)
			threads[t] = static_cast<double>(m_prefetch->takeBusyNanoseconds(t)) * 1e-9;
		const uint64_t dropped = m_prefetch->dropouts();
		const uint64_t silent = dropped - std::exchange(m_prefetchDropoutsSeen, dropped);
		const double aheadLoad = m_meter.prefetched(blockSeconds, threads.data(), aheadCount, silent);
		publishPerformance(m_meter.data());
		const uint64_t dropouts = m_device->overloads();
		m_performanceHistory.add(busy.count(), blockSeconds, jitter,
			static_cast<uint32_t>(dropouts - m_overloadsSeen) + (busy.count() > blockSeconds ? 1 : 0), aheadLoad,
			static_cast<uint32_t>(silent));
		m_overloadsSeen = dropouts;
		if (!m_prefetch->attached())
			m_programs->release();
	}

	void AudioEngine::output(const audio::DeviceBlock& block, const Program& program) noexcept
	{
		// Outputs start silent; busses that share a port add up there, in bus order. While channels listen, the main
		// mix glides to the listen dim over the block, and back once none does; the listen nodes glide the channels
		// in and out of the listen bus at the same time (ListenStrip).
		const int outputChannels = m_device->format().outputChannels;
		const float dimFrom = m_dim;
		// The control room's monitors dim instead: then the main mix plays on its own ports as it is.
		const bool monitors = program.controlRoom != nullptr && program.controlRoom->monitoring;
		const float dimTo = program.listening && !monitors ? program.listen.dim : 1.0f;
		m_dim = dimTo;
		for (size_t l = 0; l < program.outputs.size(); ++l)
		{
			const BusLink& link = program.outputs[l];
			const bool dims = link.mainMix && (dimFrom != 1.0f || dimTo != 1.0f);
			float* const* bus = program.graph.audio(link.node);
			for (size_t c = 0; c < link.ports.size(); ++c)
			{
				const int port = link.ports[c];
				if (port < 0 || port >= outputChannels)
					continue;
				float* out = block.outputs[port];
				const float* in = bus[c];
				if (!dims)
				{
					for (uint32_t i = 0; i < block.frames; ++i)
						out[i] += in[i];
					continue;
				}
				const float step = (dimTo - dimFrom) / static_cast<float>(block.frames);
				for (uint32_t i = 0; i < block.frames; ++i)
					out[i] += in[i] * (dimFrom + (step * static_cast<float>(i + 1)));
			}
		}
	}

	void AudioEngine::outputMonitoring(const audio::DeviceBlock& block, const Program& program) noexcept
	{
		// Audition and the test oscillator advance once, regardless of the number of active speaker sets.
		for (float* channel : program.monitorAudio)
			std::fill_n(channel, block.frames, 0.0f);
		for (float* channel : program.auditionAudio)
			std::fill_n(channel, block.frames, 0.0f);
		const float levelFrom = m_listenLevel;
		const float levelTo = program.listen.level;
		m_listenLevel = levelTo;
		const float step = (levelTo - levelFrom) / static_cast<float>(block.frames);
		if (program.listenNode >= 0)
		{
			const float* const* listen = program.graph.audio(program.listenNode);
			for (size_t c = 0; c < program.monitorAudio.size(); ++c)
				for (uint32_t i = 0; i < block.frames; ++i)
					program.monitorAudio[c][i] += listen[c][i] * (levelFrom + (step * static_cast<float>(i + 1)));
		}
		m_audition.process(program.auditionAudio.data(), static_cast<int>(program.auditionAudio.size()),
			program.monitorPorts, block.frames);
		const bool previewPhones = program.controlRoom != nullptr && program.controlRoom->phonesPreview;
		if (!previewPhones)
			for (size_t c = 0; c < program.monitorAudio.size() && c < program.auditionAudio.size(); ++c)
				for (uint32_t i = 0; i < block.frames; ++i)
					program.monitorAudio[c][i] += program.auditionAudio[c][i];
		audio::DeviceBlock monitoring = block;
		monitoring.outputs = program.monitorAudio.data();
		playTestSignal(monitoring, program.monitorPorts, program.stereoMain);
		if (program.controlRoom != nullptr && program.controlRoom->monitoring)
			return; // the control room plays it
		const int outputChannels = m_device->format().outputChannels;
		for (const BusLink& link : program.outputs)
		{
			if (!link.mainMix)
				continue;
			// An automated switch lets it through as it does the mix.
			const float* on = link.switches ? link.switches->channel(link.control) : nullptr;
			for (size_t c = 0; c < link.ports.size(); ++c)
			{
				const int port = link.ports[c];
				if (port < 0 || port >= outputChannels)
					continue;
				for (size_t s = 0; s < program.monitorAudio.size(); ++s)
				{
					const float gain = link.monitorGains[(c * program.monitorAudio.size()) + s];
					if (gain == 0.0f)
						continue;
					for (uint32_t i = 0; i < block.frames; ++i)
						block.outputs[port][i] += program.monitorAudio[s][i] * gain * (on != nullptr ? on[i] : 1.0f);
				}
			}
		}
	}

	void AudioEngine::playTestSignal(
		const audio::DeviceBlock& block, const std::vector<int>& ports, bool stereo) noexcept
	{
		if (!stereo || !m_testSignal.load(std::memory_order_relaxed))
		{
			m_testSignalPhase = 0.0;
			return;
		}
		// The manual doesn't say which signal: a 1 kHz sine at -20 dBFS, the same on every channel.
		constexpr double twoPi = 6.283185307179586;
		const double step = g_testSignalFrequency / m_device->format().sampleRate;
		const int outputChannels = m_device->format().outputChannels;
		for (uint32_t i = 0; i < block.frames; ++i)
		{
			const auto sample = static_cast<float>(g_testSignalLevel * std::sin(twoPi * m_testSignalPhase));
			for (const int port : ports)
				if (port >= 0 && port < outputChannels)
					block.outputs[port][i] += sample;
			m_testSignalPhase += step;
			m_testSignalPhase -= std::floor(m_testSignalPhase);
		}
	}

	void AudioEngine::meterMainMix(const audio::DeviceBlock& block, const Program& program, bool playing) noexcept
	{
		if (playing && !m_meterPlaying && m_meterResetOnStart.load(std::memory_order_relaxed))
		{
			m_mainMeter.reset();
			m_loudness.reset();
			m_loudness.resetTruePeakHold();
		}
		const bool stopped = m_meterPlaying && !playing;
		m_meterPlaying = playing;
		std::array<const float*, g_maxMeterChannels> channels{};
		int count = 0;
		if (m_renderJob != nullptr || program.metersMix)
		{
			// With the control room's monitors, or its phones on the main mix's ports, the main mix itself, whatever
			// they play and at which level. An export's private engine: what the bus's file gets. Its device lacks the
			// ports the bus may be connected to, and has the listen bus in its outputs.
			if (program.mainNode >= 0)
				for (; count < std::min(program.graph.outputChannels(program.mainNode), g_maxMeterChannels); ++count)
					channels[static_cast<size_t>(count)] = program.graph.audio(program.mainNode)[count];
		}
		else
		{
			// While lanes switch the main mix's destinations, the first one on at the block's end.
			const std::vector<int>* ports = &program.mainPorts;
			if (block.frames != 0)
				for (const BusLink& link : program.outputs)
					if (link.mainMix && link.switches && link.switches->channel(link.control)[block.frames - 1] > 0.5f)
					{
						ports = &link.ports;
						break;
					}
			for (const int port : *ports)
				if (port >= 0 && port < m_device->format().outputChannels && count < g_maxMeterChannels)
					channels[static_cast<size_t>(count++)] = block.outputs[port];
		}
		m_mainMeter.process(channels.data(), count, block.frames, m_device->format().sampleRate);
		// Measure Loudness off measures nothing; Hold on Stop off starts the measurement over at the stop (pp. 537,
		// 540).
		m_loudness.process(
			channels.data(), count, block.frames, playing && m_meterMeasureLoudness.load(std::memory_order_relaxed));
		if (stopped && !m_meterHoldOnStop.load(std::memory_order_relaxed))
			m_loudness.reset();
	}

	void AudioEngine::captureInput(const audio::DeviceBlock& block) noexcept
	{
		if (m_capturedInput.empty() || m_capturedInput[0].empty())
			return;
		const auto frames = static_cast<int64_t>(m_capturedInput[0].size());
		const int64_t offset = m_recordOffset.load(std::memory_order_relaxed); // for the whole block
		const size_t channels = std::min(m_capturedInput.size(), static_cast<size_t>(m_device->format().inputChannels));
		for (uint32_t i = 0; i < block.frames; ++i)
		{
			const time::Samples position = m_played.at(static_cast<int64_t>(block.position + i) - offset);
			if (position < 0 || position >= frames)
				continue;
			for (size_t c = 0; c < channels; ++c)
				m_capturedInput[c][static_cast<size_t>(position)] = block.inputs[c][i];
		}
	}

	void AudioEngine::captureControllerAutomation(
		const audio::DeviceBlock& block, const Program& program, const graph::TransportBlock& transport) noexcept
	{
		if (!transport.recording)
			return;
		bool pushed = false;
		const uint64_t arrangerJumps = m_transport.arrangerJumps();
		const int64_t arrangerJumpFrom = m_transport.arrangerJumpFrom();
		for (size_t i = 0; i < program.sequencers.size() && i < program.controllerInput.size(); ++i)
		{
			const Program::ControllerInput& target = program.controllerInput[i];
			if (target.track == 0 || target.controllers.none() ||
				program.aheadChannels.count(program.sequencers[i].first) != 0)
				continue;
			for (const graph::ProcessEvent& event : program.sequencers[i].second->input())
			{
				if (event.type != graph::ProcessEvent::Type::Controller)
					continue;
				const auto controller = static_cast<uint8_t>(event.key % 128U);
				if (!target.controllers.test(controller))
					continue;
				// recordedAt is -1 for the frames before a punch in or after a punch out in the block that crosses
				// them: the recorder keeps those out of the part, and the lane takes only what recording played.
				const auto frame = static_cast<int64_t>(block.position + event.offset);
				const time::Samples recorded = m_played.recordedAt(frame);
				if (recorded < 0)
					continue;
				const time::Samples position =
					recorded + (target.latencyCompensation ? m_midiLatency.load(std::memory_order_relaxed) : 0);
				ControllerAutomationInput message;
				message.track = target.track;
				message.position = position;
				message.controller = controller;
				message.channel = event.channel;
				message.value = event.value / g_maxControllerValue;
				const PlayedLap played = m_played.lapAt(frame);
				message.lap = played.lap;
				message.arrangerJumps = arrangerJumps;
				message.locates = played.locates;
				message.lapFrom = played.right;
				message.arrangerJumpFrom = arrangerJumpFrom;
				// Full: the newest messages are dropped, as midi.capture drops what doesn't fit.
				if (!m_controllerInput.tryPush(message))
					break;
				pushed = true;
			}
		}
		if (pushed)
			m_controllerInputPending.store(true, std::memory_order_release);
	}

	std::vector<ControllerAutomationInput> AudioEngine::takeControllerAutomationInput()
	{
		// Before popping: a message that arrives meanwhile sets it again, so the cue thread posts another write.
		m_controllerInputPending.store(false, std::memory_order_release);
		std::vector<ControllerAutomationInput> result;
		ControllerAutomationInput input;
		while (m_controllerInput.tryPop(input))
			result.push_back(input);
		return result;
	}

	audio::DummyDevice& AudioEngine::requireDummy()
	{
		require(m_device != nullptr, "there is no audio device; set one with audio.setDevice");
		require(m_dummy != nullptr, "only the dummy device renders offline and captures its output");
		return *m_dummy;
	}

	void AudioEngine::closeDevice()
	{
		if (m_clickAudition)
		{
			m_clickAudition = false;
			m_clickSource.reset();
			if (m_engine != nullptr)
				m_engine->broadcast("metronome.auditionChanged", {{"enabled", false}});
		}
		if (m_device || m_lost)
			++m_closed;
		stopDevice();
		if (m_device)
			stopMonitoringDirectly(); // the hardware would go on monitoring
		if (m_device && m_device->workgroup() != nullptr)
			m_workers.reset(); // the workers are in the device's workgroup, which ends with it
		m_device.reset();
		{
			const std::scoped_lock lock(m_hardwareAccess.mutex);
			++m_hardwareAccess.device;
		}
		clearPerformance(); // the old device's numbers would stay up until the new one processes a block
		m_dummy = nullptr;
		m_inputPorts.clear();
		m_outputPorts.clear();
		m_programs.reset();
		m_prefetchChains.clear(); // of the old device's rate and block size
		m_prefetchedChannels = 0;
		m_recordLatency = 0;
		m_recordOffset.store(0, std::memory_order_relaxed);
		m_midiLatency.store(0, std::memory_order_relaxed);
		m_directMonitoring = false;
		m_played = PlayedPositions();
		m_recorder.prepare(0, 0); // ends a recording
		m_capturedInput.clear();
		m_tap.clear(); // the next device starts at position 0
		for (auto& entry : m_sequencers)
			entry.second->discardQueued();
		m_lost.reset();
		m_waitingForDevice = false;
	}

	void AudioEngine::replaceDevice(
		CommandContext& context, Json parameters, const Json& dummy, bool retry, bool announceFallback)
	{
		const bool remember = parameters.value("remember", false);
		const bool fallBack = parameters.value("fallBackToDummy", false);
		const bool running = m_device ? m_device->running() : m_lost && m_lost->restart;
		const bool start = parameters.value("start", running || m_startAfterFailure);
		// What the command does with the device, not what audio.reset opens it again with.
		for (const char* key : {"remember", "fallBackToDummy", "start"})
			parameters.erase(key);
		const std::string chosen = parameters.value("backend", std::string("dummy")); // as remember saves it
		if (chosen.empty())
		{
			const std::string platform = audio::defaultBackend();
			const bool has = std::any_of(m_backends.begin(), m_backends.end(),
				[&platform](const std::unique_ptr<audio::Backend>& backend) { return backend->name() == platform; });
			parameters["backend"] = has || m_backends.empty() ? platform : m_backends.front()->name();
		}
		const std::string backend = parameters.value("backend", std::string("dummy"));
		const std::string device = parameters.value("device", std::string());
		const uint64_t closed = m_closed;
		// A failure leaves no device, or one that doesn't run: the next device runs if this one was to, so that a
		// driver that failed in Studio Setup doesn't stop playback for good. And failed only describes the fallback
		// that plays instead while it does.
		const auto failing = [this, start, closed]
		{
			m_startAfterFailure = start && !(m_device && m_device->running());
			if (m_closed != closed)
			{
				m_failed = nullptr;
				m_failedParameters = nullptr;
			}
		};
		const auto open = [this, &parameters, start]
		{
			setDevice(parameters);
			if (start)
				startDevice();
		};
		std::exception_ptr failure;
		std::string failureReason;
		try
		{
			open();
		}
		catch (const std::exception& error)
		{
			failure = std::current_exception();
			failureReason = error.what();
			if (fallBack && backend != "dummy" && retry && dynamic_cast<const audio::DeviceError*>(&error) != nullptr)
			{
				try
				{
					open();
					failure = nullptr;
				}
				catch (const std::exception& retryError)
				{
					failure = std::current_exception();
					failureReason = retryError.what();
				}
			}
			if (failure)
			{
				if (!fallBack || backend == "dummy")
				{
					failing();
					std::rethrow_exception(failure);
				}
				Json failed = {{"backend", backend}, {"device", device}, {"reason", failureReason}};
				closeDevice(); // one that opened but didn't start
				// With the fallback device default, the backend's default device first, as for a lost device, unless
				// it is the one that failed. Then the dummy device without capture memory. Both at the sample rate
				// and block size asked for, unless the dummy device's parameters are given.
				std::vector<Json> fallbacks;
				const auto configured = std::find_if(m_backends.begin(), m_backends.end(),
					[&backend](const std::unique_ptr<audio::Backend>& candidate)
					{ return candidate->name() == backend; });
				if (m_settings.get(settings::g_audioFallbackDevice) == "default" && !device.empty() &&
					configured != m_backends.end() && (*configured)->defaultDevice() != device)
					fallbacks.push_back({{"backend", backend}});
				fallbacks.push_back({{"backend", "dummy"}, {"captureSeconds", 0}});
				for (Json& fallback : fallbacks)
				{
					if (parameters.contains("sampleRate"))
						fallback["sampleRate"] = parameters.at("sampleRate");
					if (parameters.value("blockSize", int64_t{0}) > 0)
						fallback["blockSize"] = parameters.at("blockSize");
				}
				if (dummy.is_object())
					fallbacks.back() = dummy;
				for (const Json& fallback : fallbacks)
				{
					try
					{
						setDevice(fallback);
						if (start)
							startDevice();
					}
					catch (const std::exception& fallbackError)
					{
						logging::warning("Cannot play on the fallback device ({}) either: {}",
							fallback.at("backend").get<std::string>(), fallbackError.what());
						closeDevice();
						continue;
					}
					const std::string instead =
						m_backend == "dummy" ? std::string("the dummy device") : m_backend + " " + m_device->info().id;
					logging::warning("Cannot use the audio device ({} {}), playing on {} instead: {}", backend, device,
						instead, failureReason);
					if (announceFallback)
					{
						Json playing = {
							{"backend", m_backend}, {"id", m_device->info().id}, {"name", m_device->info().name}};
						context.emit("audio.fallback", {{"failed", failed}, {"device", std::move(playing)}});
					}
					m_failed = std::move(failed);
					m_failedParameters = std::move(parameters);
					m_startAfterFailure = false;
					return;
				}
				logging::warning("Cannot use the audio device ({} {}): {}", backend, device, failureReason);
				failing();
				std::rethrow_exception(failure);
			}
		}
		m_failed = nullptr;
		m_failedParameters = nullptr;
		m_startAfterFailure = false;
		if (remember)
			m_engine->setSettings(context, {{"audio.backend", chosen}, {"audio.device", device}});
	}

	void AudioEngine::setDevice(const Json& parameters, bool keepMeasurement)
	{
		const auto name = parameters.value("backend", std::string("dummy"));
		const auto backend = std::find_if(m_backends.begin(), m_backends.end(),
			[&name](const std::unique_ptr<audio::Backend>& candidate) { return candidate->name() == name; });
		if (backend == m_backends.end())
		{
			std::string names;
			for (const std::unique_ptr<audio::Backend>& candidate : m_backends)
				names.append(names.empty() ? "" : ", ").append(candidate->name());
			throw CommandError("no audio backend " + name + "; there are " + names);
		}

		const auto recordShift = parameters.value("recordShift", int64_t{0});
		require(
			recordShift >= -g_maxLatency && recordShift <= g_maxLatency, "recordShift must be from -65536 to 65536");
		const bool adjustRecordLatency = parameters.value("adjustRecordLatency", true);
		const bool directMonitoring = parameters.value("directMonitoring", false);
		const double captureSeconds = parameters.value("captureSeconds", name == "dummy" ? 60.0 : 0.0);
		require(captureSeconds >= 0.0 && captureSeconds <= g_maxCaptureSeconds, "captureSeconds must be from 0 to 600");
		if (name == "dummy")
		{
			openDummy(parameters);
		}
		else
		{
			for (const char* key :
				{"inputChannels", "outputChannels", "input", "inputLatency", "outputLatency", "loopback"})
				require(!parameters.contains(key), std::string("only the dummy device takes ") + key);
			audio::DeviceConfig config;
			config.device = parameters.value("device", std::string());
			config.sampleRate = parameters.value("sampleRate", 0.0);
			const auto blockSize = parameters.value("blockSize", int64_t{0});
			require(blockSize >= 0 && blockSize <= 8192, "blockSize must be from 0 (the driver's choice) to 8192");
			config.blockSize = static_cast<uint32_t>(blockSize);
			config.clockSource = parameters.value("clockSource", std::string());

			// Drivers often allow one open device at a time: close the old one first.
			closeDevice();
			m_generator = nullptr;
			m_device = (*backend)->open(config);
		}
		const audio::DeviceInfo info = m_device->info();
		if (directMonitoring && !info.canMonitorDirectly)
		{
			const std::string device = info.name;
			closeDevice();
			throw CommandError("the driver of " + device + " can't monitor directly");
		}
		// Without a sample rate asked for, the device runs at the project's if it can, unless an external clock sets
		// its rate.
		m_projectRate = m_snapshots.latest().sampleRate;
		if (!parameters.contains("sampleRate") && !parameters.value("externallyClocked", false) &&
			m_device->format().sampleRate != m_projectRate && supports(info, m_projectRate))
		{
			Json atProjectRate = parameters;
			atProjectRate["sampleRate"] = m_projectRate;
			setDevice(atProjectRate, keepMeasurement);
			m_parameters = parameters; // the engine chose the rate, the user didn't (#2473): don't store it
			return;
		}
		m_backend = name;
		m_parameters = parameters;
		m_directMonitoring = directMonitoring;
		m_recordShift = recordShift;
		m_adjustRecordLatency = adjustRecordLatency;
		// Before the latency is read, so that a change the driver reports in between isn't lost.
		m_device->onLatencyChange(
			[engine = m_engine]
			{
				if (engine != nullptr)
					engine->post("audio.updateLatency");
			});
		m_recordOffset = recordOffset();
		m_inputLatency = m_device->latency().input;
		m_outputLatency = m_device->latency().output;
		m_silenceReason = m_device->silenceReason();
		if (const std::string reason = m_device->missingInputReason(); !reason.empty())
			logging::warning("The audio device {} plays without inputs: {}", info.name, reason);
		prepareRecorder();
		m_loudness.prepare(m_device->format().sampleRate, keepMeasurement);
		if (!keepMeasurement)
			resetSideMeasurements();
		m_recordSetup = {}; // its pre-record follows the device's sample rate
		m_capturedInput.assign(static_cast<size_t>(m_device->format().inputChannels),
			std::vector<float>(static_cast<size_t>(std::llround(captureSeconds * m_device->format().sampleRate))));
		m_inputPorts = portNames(info.inputs, m_device->format().inputChannels, "Input ");
		m_outputPorts = portNames(info.outputs, m_device->format().outputChannels, "Output ");
		m_sync.setAudioInputs(m_inputPorts);
		m_device->onReset(
			[engine = m_engine]
			{
				if (engine != nullptr)
					engine->post("audio.reset");
			});
		startWorkersOrFallBack();
		rebuild();
	}

	bool AudioEngine::reset(bool loseIfStartFails)
	{
		require(m_device != nullptr || m_lost, "there is no audio device; set one with audio.setDevice");
		// While a device is lost, it is the one to open: a fallback that plays gives way to it.
		const std::optional<Lost> lost = m_lost;
		const bool fellBack = lost && m_device;
		const bool running = m_device ? m_device->running() : lost && lost->restart;
		const std::optional<std::string> input = m_device ? std::optional(inputIdentity()) : std::nullopt;
		const std::string backend = lost ? lost->backend : m_backend;
		const Json parameters = lost ? lost->parameters : m_parameters;
		const std::string id = lost ? lost->device : m_device->info().id;
		std::string name = lost ? lost->name : m_device->info().name;
		if (name.empty()) // a driver that reports none: the status line shows something
			name = id;
		if (!lost)
			logging::info("Resetting the audio device ({} {})", backend, id);
		// The measurement goes on across the restart. Only a restart for a dropout is one (the reference manual,
		// p. 1589), and backends report that dropout before they ask for the reset; the restart itself adds nothing.
		std::optional<PerformanceData> measured;
		uint64_t dropouts = 0;
		uint64_t missed = 0; // dropouts that no block has put into the history yet
		if (m_device)
		{
			stopDevice(); // the audio thread leaves the meter
			if (m_resetPerformance.exchange(false, std::memory_order_acq_rel))
				m_meter.reset();
			measured = m_meter.data();
			dropouts = m_deviceOverloadsKept + (m_device->overloads() - m_deviceOverloadsBefore);
			missed = m_device->overloads() - m_overloadsSeen;
		}
		const std::string fallbackBefore = fellBack ? deviceIdentity() : std::string();
		try
		{
			setDevice(parameters, true); // the loudness measurement goes on too
			if (input && inputIdentity() != *input)
				endRecording();
			if (measured)
			{
				m_meter.resume(*measured);
				m_deviceOverloadsKept = dropouts;
				m_overloadsSeen -= missed;
				publishPerformance(m_meter.data());
			}
			// Some ASIO drivers open without their hardware and only fail to start: that is lost too (#472).
			if (running && loseIfStartFails)
				startDevice();
		}
		catch (const std::exception& error)
		{
			// E.g. unplugged: the engine goes on without it, or on the fallback, and tries again until it returns.
			closeDevice();
			resetSideMeasurements(); // the measurement ends with the device
			if (!lost)
			{
				logging::warning(
					"The audio device ({} {}) is lost, trying again until it returns: {}", backend, id, error.what());
				m_lostListing = Json();
				endRecording();
			}
			m_lost = Lost{backend, parameters, id, name, error.what(), running};
			failOver(fellBack ? input : std::nullopt);
			if (fellBack && !m_device)
				endRecording(); // the fallback is gone too
			waitForDevice();
			// A try that fails as before and opens the same fallback again changes nothing (#467).
			const std::string fallbackAfter = m_device ? deviceIdentity() : std::string();
			// One that fails for another reason is announced and logged once, as lost.reason changes.
			return !lost || fallbackAfter != fallbackBefore || lost->reason != m_lost->reason;
		}
		if (lost)
			logging::info("The audio device ({} {}) is back", backend, id);
		if (running && !loseIfStartFails)
			startDevice();
		return true;
	}

	std::string AudioEngine::deviceIdentity() const
	{
		return m_backend + " " + m_device->info().id + " " + m_device->inputId();
	}

	std::string AudioEngine::inputIdentity() const
	{
		return m_backend + " " + m_device->inputId();
	}

	void AudioEngine::endRecording()
	{
		m_transport.endRecording();
		if (m_engine != nullptr)
			m_engine->post("transport.update"); // announces it
	}

	bool AudioEngine::reconnect()
	{
		if (!m_lost)
			return false;
		if (!m_device)
			return reset();
		// A fallback plays, which every try closes first: that would cut or end a recording on it, or hold back a punch
		// in to come (#3019), so the lost device waits for the recording's end and is then tried at once. The end comes
		// with the last input on its way, unless the fallback is stopped: then no more input comes.
		if (m_transport.recordsOrWill() || (m_device->running() && m_recorder.receiving()))
		{
			m_backoff = g_reconnectInterval;
			m_nextTry = std::chrono::steady_clock::now();
			return false;
		}
		// The listing is kept on every call, so a device that drops out and returns as before counts as a change.
		Json listing;
		const Listed listed = lostDeviceListed(listing);
		const bool listChanged = listing != m_lostListing;
		m_lostListing = std::move(listing);
		if (listed == Listed::No)
			return false;
		const auto now = std::chrono::steady_clock::now();
		if (listed == Listed::Yes && listChanged) // listed anew, or the list changed: try now
		{
			m_backoff = g_reconnectInterval;
			m_nextTry = now;
		}
		if (now < m_nextTry)
			return false;
		const bool changed = reset();
		if (m_lost && m_device) // it failed again: a listed device's tries back off (#467)
		{
			m_backoff = std::min<std::chrono::steady_clock::duration>(2 * m_backoff, g_uncertainReconnectInterval);
			m_nextTry = now + (listed == Listed::Yes ? m_backoff : g_uncertainReconnectInterval);
		}
		return changed;
	}

	AudioEngine::Listed AudioEngine::lostDeviceListed(Json& listing) const
	{
		if (!m_lost)
			return Listed::No;
		listing = m_dummyUnplugged;
		if (m_lost->backend == "dummy")
			return m_dummyUnplugged ? Listed::No : Listed::Yes;
		for (const std::unique_ptr<audio::Backend>& backend : m_backends)
		{
			if (backend->name() != m_lost->backend)
				continue;
			try
			{
				const std::vector<audio::DeviceInfo> devices = backend->devices();
				listing = Json::array();
				for (const audio::DeviceInfo& info : devices)
					listing.push_back(toJson(info));
				const auto found = std::find_if(devices.begin(), devices.end(),
					[this](const audio::DeviceInfo& info) { return info.id == m_lost->device; });
				if (found == devices.end())
					return Listed::No;
				if (found->unavailableReason.empty())
					return Listed::Yes;
				return backend->listsPresence() ? Listed::No : Listed::Maybe;
			}
			catch (const std::exception&)
			{
				return Listed::No;
			}
		}
		return Listed::No;
	}

	void AudioEngine::failOver(const std::optional<std::string>& input)
	{
		const std::string fallback = m_settings.get(settings::g_audioFallbackDevice);
		if (fallback == "none" || !m_lost)
			return;
		const Lost lost = *m_lost;
		// The dummy device without capture memory, which it would only fill with what can't be heard.
		std::vector<Json> candidates;
		if (fallback == "default" && lost.backend != "dummy")
		{
			const auto configured = std::find_if(m_backends.begin(), m_backends.end(),
				[&lost](const std::unique_ptr<audio::Backend>& candidate)
				{ return candidate->name() == lost.backend; });
			if (configured != m_backends.end() && (*configured)->defaultDevice() != lost.device)
				candidates.push_back({{"backend", lost.backend}});
		}
		candidates.push_back({{"backend", "dummy"}, {"captureSeconds", 0}});
		for (const Json& parameters : candidates)
		{
			try
			{
				m_failingOver = true;
				setDevice(parameters); // which ends the loss
				m_failingOver = false;
				m_lost = lost;
				m_nextTry = std::chrono::steady_clock::now() + g_uncertainReconnectInterval;
				if (input && inputIdentity() != *input)
					endRecording(); // the fallback that recorded is lost too
				if (lost.restart)
					startDevice();
				logging::info("Playing on {} {} until the audio device returns", m_backend, m_device->info().id);
				return;
			}
			catch (const std::exception& error)
			{
				m_failingOver = false;
				closeDevice();
				logging::warning("Cannot play on the fallback device ({}): {}",
					parameters.at("backend").get<std::string>(), error.what());
			}
		}
		m_lost = lost;
	}

	void AudioEngine::reopen(const Json& parameters, bool running)
	{
		setDevice(parameters);
		if (running)
			startDevice();
	}

	void AudioEngine::set(const Json& changes)
	{
		require(m_device != nullptr, "there is no audio device; set one with audio.setDevice");
		require(!m_lost,
			"the audio device is lost and a fallback plays (lost in audio.get); audio.setDevice picks "
			"another one");
		const bool running = m_device->running();
		const Json old = m_parameters;
		Json parameters = old;
		parameters.update(changes);
		try
		{
			reopen(parameters, running);
		}
		catch (const std::exception&)
		{
			try
			{
				reopen(old, running);
			}
			catch (const std::exception& error)
			{
				logging::warning("Cannot open the audio device again with its old settings: {}", error.what());
			}
			throw;
		}
	}

	int64_t AudioEngine::recordOffset() const
	{
		const audio::DeviceLatency latency = m_device->latency();
		const int64_t path = m_adjustRecordLatency ? static_cast<int64_t>(m_recordLatency) : 0;
		return std::clamp<int64_t>(
			int64_t{latency.input} + latency.output + path - m_recordShift, 0, g_maxRecordOffset);
	}

	bool AudioEngine::updateLatency(const Json& parameters)
	{
		require(m_device != nullptr, "there is no audio device; set one with audio.setDevice");
		const bool set = parameters.contains("inputLatency") || parameters.contains("outputLatency");
		if (set)
		{
			require(m_dummy != nullptr, "only the dummy device takes inputLatency and outputLatency");
			require(!m_device->running(), "the audio device is running");
			const audio::DeviceLatency current = m_dummy->latency();
			const auto input = parameters.value("inputLatency", int64_t{current.input});
			const auto output = parameters.value("outputLatency", int64_t{current.output});
			require(input >= 0 && input <= g_maxLatency && output >= 0 && output <= g_maxLatency,
				"inputLatency and outputLatency must be from 0 to 65536");
			const bool loopback = m_parameters.value("loopback", false);
			require(!loopback || input + output >= m_device->format().blockSize,
				"the dummy device's loopback needs inputLatency + outputLatency of at least a block");
			m_dummy->setLatency({static_cast<uint32_t>(input), static_cast<uint32_t>(output)}, loopback);
			m_parameters["inputLatency"] = input; // for audio.reset
			m_parameters["outputLatency"] = output;
		}
		// A device that starts or stops playing silence reports it as a latency change (#422).
		std::string silenceReason = m_device->silenceReason();
		const bool silence = silenceReason != m_silenceReason;
		m_silenceReason = std::move(silenceReason);
		// The audio thread takes it at its next block, for the MIDI output.
		const uint32_t inputLatency = m_device->latency().input;
		const bool inputChanged = inputLatency != m_inputLatency.exchange(inputLatency, std::memory_order_relaxed);
		const uint32_t outputLatency = m_device->latency().output;
		const bool outputChanged = outputLatency != m_outputLatency.exchange(outputLatency, std::memory_order_relaxed);
		if (inputChanged || outputChanged)
			failHardware("the audio device's latency changed");
		m_midiLatency.store(
			std::clamp<int64_t>(static_cast<int64_t>(outputLatency) + m_recordLatency, 0, g_maxRecordOffset),
			std::memory_order_relaxed);
		if (m_programs &&
			(!m_programs->latest().externalSlots.empty() || !m_programs->latest().externalInstruments.empty()) &&
			deviceRoundTrip() != m_externalRoundTrip)
			rebuild();
		const int64_t offset = recordOffset();
		if (offset == m_recordOffset.load(std::memory_order_relaxed))
			return set || silence || outputChanged;
		// The audio thread takes it at its next block and keeps the positions it has, which cover any offset.
		m_recordOffset.store(offset, std::memory_order_relaxed);
		return true;
	}

	Json AudioEngine::devices() const
	{
		Json backends = Json::array();
		for (const std::unique_ptr<audio::Backend>& backend : m_backends)
		{
			Json entry = {{"name", backend->name()}, {"devices", Json::array()}};
			try
			{
				for (const audio::DeviceInfo& info : backend->devices())
					entry["devices"].push_back(toJson(info));
			}
			catch (const std::exception& error)
			{
				entry["error"] = error.what();
			}
			backends.push_back(std::move(entry));
		}
		return {{"backends", std::move(backends)}};
	}

	Json AudioEngine::ports() const
	{
		const RenderSnapshot& snapshot = m_snapshots.latest();
		const std::vector<std::vector<int>> used = devicePorts(snapshot.busses, m_inputPorts, m_outputPorts);
		const Json& saved = m_settings.value("audio.portSettings");
		const auto list = [this, &saved](const std::vector<std::string>& names, bool input)
		{
			Json ports = Json::array();
			for (const std::string& name : names)
			{
				const Json setting = saved.value(portKey(input, name), Json::object());
				const std::string showAs = setting.value("showAs", std::string());
				ports.push_back({{"name", name}, {"showAs", showAs.empty() ? name : showAs},
					{"visible", setting.value("visible", true)}, {"busses", Json::array()}, {"cueMixes", Json::array()},
					{"controlRoom", m_controlRoom.users(name, input)}});
			}
			return ports;
		};
		Json inputs = list(m_inputPorts, true);
		Json outputs = list(m_outputPorts, false);
		Json busses = Json::array();
		Json cueMixes = Json::array();
		Json missing = Json::array();
		Json beyond = Json::array();
		Json mainMix = nullptr;
		for (size_t b = 0; b < snapshot.busses.size(); ++b)
		{
			const RenderBus& bus = snapshot.busses[b];
			const bool input = bus.direction == BusDirection::Input;
			// Lists the bus or cue mix as a user of a port or missing port, once.
			const auto addUser = [&bus](Json& port)
			{
				Json& users = port[bus.cue ? "cueMixes" : "busses"];
				if (users.empty() || users.back() != bus.id)
					users.push_back(bus.id);
			};
			if (bus.mainMix)
				mainMix = bus.id;
			const std::vector<std::string>& names = input ? m_inputPorts : m_outputPorts;
			Json ports = Json::array();
			for (const int port : used[b])
				ports.push_back(port >= 0 ? Json(names[static_cast<size_t>(port)]) : Json(nullptr));
			(bus.cue ? cueMixes : busses).push_back({{bus.cue ? "cue" : "bus", bus.id}, {"ports", std::move(ports)}});
			if (bus.parent >= 0 || bus.parentChannel != 0)
				continue; // child busses use their parent's
			for (const int port : used[b])
				if (port >= 0)
					addUser((input ? inputs : outputs)[static_cast<size_t>(port)]);
			// A bus on consecutive ports has no names that could be missing: its channels past the device's ports. A
			// cue mix without ports has none on purpose.
			Json silent = Json::array();
			for (size_t c = 0; bus.ports.empty() && !bus.cue && c < used[b].size(); ++c)
				if (used[b][c] < 0)
					silent.push_back(c);
			if (!silent.empty())
				beyond.push_back(
					{{"bus", bus.id}, {"direction", input ? "input" : "output"}, {"channels", std::move(silent)}});
			std::vector<std::string> configured = bus.ports;
			for (const HardwareRoute& route : bus.directRouting.destinations)
				configured.insert(configured.end(), route.ports.begin(), route.ports.end());
			for (const std::string& name : configured)
			{
				if (name.empty())
					continue;
				const auto at = std::find(names.begin(), names.end(), name);
				if (at != names.end())
				{
					addUser((input ? inputs : outputs)[static_cast<size_t>(at - names.begin())]);
					continue;
				}
				auto entry = std::find_if(missing.begin(), missing.end(), [&name, input](const Json& port)
					{ return port.at("name") == name && (port.at("direction") == "input") == input; });
				if (entry == missing.end())
				{
					missing.push_back({{"name", name}, {"direction", input ? "input" : "output"},
						{"busses", Json::array()}, {"cueMixes", Json::array()}});
					entry = std::prev(missing.end());
				}
				addUser(*entry);
			}
		}
		return {{"inputs", std::move(inputs)}, {"outputs", std::move(outputs)}, {"busses", std::move(busses)},
			{"cueMixes", std::move(cueMixes)}, {"missing", std::move(missing)}, {"beyondDevice", std::move(beyond)},
			{"mainMix", std::move(mainMix)}};
	}

	std::string AudioEngine::portKey(bool input, const std::string& name) const
	{
		return m_backend + '/' + m_device->info().id + (input ? "/in/" : "/out/") + name;
	}

	Json AudioEngine::setPort(Engine& engine, CommandContext& context)
	{
		require(m_device != nullptr, "there is no audio device; set one with audio.setDevice");
		Json changes = context.parameters();
		const bool input = changes.at("input").get<bool>();
		const auto name = changes.at("name").get<std::string>();
		const std::vector<std::string>& names = input ? m_inputPorts : m_outputPorts;
		const auto found = std::find(names.begin(), names.end(), name);
		require(found != names.end(), std::string(input ? "no input port " : "no output port ") + name);
		changes.erase("input");
		changes.erase("name");
		// The engine applies the changed setting and sends audio.portsChanged (portSettingsChanged).
		engine.modifySetting(context, "audio.portSettings",
			[this, input, &name, &changes](const Json& value)
			{
				return settings::changeEntry(value, portKey(input, name), changes, {{"showAs", ""}, {"visible", true}});
			});
		return ports().at(input ? "inputs" : "outputs").at(static_cast<size_t>(found - names.begin()));
	}

	void AudioEngine::openDummy(const Json& parameters)
	{
		if (const auto device = parameters.find("device"); device != parameters.end())
			require(
				device->get<std::string>() == "dummy", "the dummy backend has no device " + device->get<std::string>());
		if (const auto clock = parameters.find("clockSource"); clock != parameters.end())
			throw CommandError("the dummy device has no clock source " + clock->get<std::string>());
		if (m_dummyUnplugged && !m_failingOver)
			throw audio::DeviceError("the dummy device is unplugged (audio.simulateDeviceLoss)");

		audio::DeviceFormat format;
		format.sampleRate = parameters.value("sampleRate", format.sampleRate);
		const auto blockSize = parameters.value("blockSize", int64_t{format.blockSize});
		const auto inputs = parameters.value("inputChannels", int64_t{format.inputChannels});
		const auto outputs = parameters.value("outputChannels", int64_t{format.outputChannels});
		const double seconds = parameters.value("captureSeconds", 60.0); // checked by setDevice
		const auto inputLatency = parameters.value("inputLatency", int64_t{0});
		const auto outputLatency = parameters.value("outputLatency", int64_t{0});
		const bool loopback = parameters.value("loopback", false);
		require(format.sampleRate >= 8000.0 && format.sampleRate <= 384000.0, "sampleRate must be from 8000 to 384000");
		require(blockSize >= 1 && blockSize <= 8192, "blockSize must be from 1 to 8192");
		require(inputs >= 0 && inputs <= 64, "inputChannels must be from 0 to 64");
		require(outputs >= 0 && outputs <= 64, "outputChannels must be from 0 to 64");
		require(
			inputLatency >= 0 && inputLatency <= g_maxLatency && outputLatency >= 0 && outputLatency <= g_maxLatency,
			"inputLatency and outputLatency must be from 0 to 65536");
		require(!loopback || inputLatency + outputLatency >= blockSize,
			"the dummy device's loopback needs inputLatency + outputLatency of at least a block");
		require(!loopback || !parameters.contains("input"), "the dummy device's input is its loopback or a generator");
		format.blockSize = static_cast<uint32_t>(blockSize);
		format.inputChannels = static_cast<int>(inputs);
		format.outputChannels = static_cast<int>(outputs);

		// Check the input before anything changes.
		std::shared_ptr<graph::Processor> generator;
		graph::EventBuffer settings(graph::g_maxEventsPerBlock);
		if (const auto input = parameters.find("input"); input != parameters.end())
		{
			const auto id = input->at("processor").get<std::string>();
			const processors::BuiltinInfo& info = generatorInfo(id);
			const Json values = input->value("parameters", Json::object()); // items() needs it to outlive the loop
			for (const auto& [name, value] : values.items())
			{
				const auto parameter = std::find_if(info.parameters.begin(), info.parameters.end(),
					[&name = name](const processors::ParameterInfo& p) { return p.name == name; });
				require(parameter != info.parameters.end(), std::string(id).append(" has no parameter ").append(name));
				require(value.is_number(), "parameter " + name + " must be a number");
				graph::ProcessEvent event;
				event.type = graph::ProcessEvent::Type::Parameter;
				event.parameter = parameter->id;
				event.parameterValue = std::clamp(value.get<double>(), parameter->minimum, parameter->maximum);
				settings.add(event);
			}
			generator = processors::createBuiltin(id);
			generator->prepareFor(format.sampleRate, format.blockSize);
			m_generatorOut.clear();
			generator->process(
				{nullptr, 0, 0, settings, m_generatorOut, graph::TransportBlock{}}); // applies the parameters
		}

		closeDevice();
		m_generator = std::move(generator);
		const auto captureFrames = static_cast<size_t>(std::llround(seconds * format.sampleRate));
		auto device = std::make_unique<audio::DummyDevice>(format, captureFrames);
		device->setLatency({static_cast<uint32_t>(inputLatency), static_cast<uint32_t>(outputLatency)}, loopback);
		m_dummy = device.get();
		m_device = std::move(device);
		if (m_generator)
			m_dummy->setInput(
				[this](float* const* channels, int count, uint32_t frames, uint64_t /*position*/)
				{
					m_generatorOut.clear();
					m_generator->process(
						{channels, count, frames, m_generatorEvents, m_generatorOut, graph::TransportBlock{}});
				});
	}

	void AudioEngine::setProcessing(const Json& parameters)
	{
		const bool multiProcessing = parameters.value("multiProcessing", m_multiProcessing);
		const auto threads = parameters.value("threads", static_cast<int64_t>(m_threads));
		require(threads >= 1 && threads <= g_maxThreads, "threads must be from 1 to 64");
		require(!m_device || !m_device->running(), "the audio device is running");
		const bool previousMultiProcessing = m_multiProcessing;
		const size_t previousThreads = m_threads;
		m_multiProcessing = multiProcessing;
		m_threads = static_cast<size_t>(threads);
		clearPerformance(); // threads that are dropped and added again would resume their old averages
		resetSideMeasurements();
		m_workers.reset(); // a new try at real-time priority
		if (!m_device)
			return;
		try
		{
			startWorkers();
		}
		catch (const std::system_error& error)
		{
			// Back to the settings that worked, as far as the system still lets them.
			m_multiProcessing = previousMultiProcessing;
			m_threads = previousThreads;
			startWorkersOrFallBack();
			throw CommandError(std::string("could not start the processing threads: ") + error.what());
		}
	}

	void AudioEngine::startWorkers()
	{
		const size_t wanted = plannedThreads() - 1;
		const audio::DeviceFormat& format = m_device->format();
		const double period = format.blockSize / format.sampleRate;
		// A device that restarts with the same period keeps the workers and their priority: on Linux each new worker
		// asks rtkit again, which grants only so many requests in a burst (#463). Workers that a device's audio
		// workgroup (macOS) has to take in start anew.
		if (m_workers && wanted == m_workersWanted && period == m_workersPeriod && m_device->workgroup() == nullptr)
			return;
		m_workers.reset();
		m_limitedBy = Limit::None;
		if (wanted == 0)
			return;
		// The audio thread waits for nodes that workers hold: a worker without real-time priority that the OS
		// preempts would make it miss its deadline. Only workers that got it help, if any.
		m_workers = std::make_unique<rt::WorkerPool>(wanted, period, m_device->workgroup(), true);
		m_workersWanted = wanted;
		m_workersPeriod = period;
		if (m_workers->workers() < wanted)
		{
			m_limitedBy = Limit::Realtime;
			logging::warning("{} of {} processing threads got real-time priority; processing with {}",
				m_workers->workers(), wanted, m_workers->workers() + 1);
		}
	}

	void AudioEngine::startWorkersOrFallBack()
	{
		try
		{
			startWorkers();
		}
		catch (const std::system_error& error)
		{
			m_workers.reset();
			m_limitedBy = Limit::System;
			logging::warning(
				"Could not start the processing threads ({}); processing on the audio thread only", error.what());
		}
	}

	size_t AudioEngine::plannedThreads() const
	{
		// More threads than cores only wait for each other: a worker that holds a node loses its core to the ones
		// spinning for the next.
		return m_multiProcessing ? std::min(m_threads, rt::hardwareThreads()) : 1;
	}

	size_t AudioEngine::defaultThreads()
	{
		// About one per physical core: the second hardware thread of a core adds little to DSP code, and the disk
		// streams, the command thread, the UI and the plugin host processes need cores too.
		return std::max<size_t>(rt::hardwareThreads() / 2, 1);
	}

	Json AudioEngine::processingStatus() const
	{
		const size_t active = m_device ? 1 + (m_workers ? m_workers->workers() : 0) : plannedThreads();
		Json limitedBy = nullptr;
		if (active < m_threads)
		{
			if (!m_multiProcessing)
				limitedBy = "multiProcessing";
			else if (m_device && m_limitedBy == Limit::Realtime)
				limitedBy = "realtime";
			else if (m_device && m_limitedBy == Limit::System)
				limitedBy = "system";
			else
				limitedBy = "hardware";
		}
		return {{"multiProcessing", m_multiProcessing}, {"threads", m_threads}, {"activeThreads", active},
			{"limitedBy", std::move(limitedBy)}};
	}

	Json AudioEngine::status() const
	{
		const Json processing = processingStatus();
		const double projectRate = m_snapshots.latest().sampleRate;
		const std::string recordBitDepth = m_snapshots.latest().recordBitDepth;
		const Json testSignal = {
			{"playing", m_testSignal.load(std::memory_order_relaxed)}, {"available", stereoMainMix()}};
		Json lost = nullptr;
		if (m_lost)
			lost = {{"backend", m_lost->backend}, {"device", m_lost->device}, {"name", m_lost->name},
				{"reason", m_lost->reason}, {"restart", m_lost->restart}};
		if (!m_device)
		{
			return {{"device", nullptr}, {"running", false}, {"position", 0}, {"projectSampleRate", projectRate},
				{"recordBitDepth", recordBitDepth}, {"capturedFrames", 0}, {"droppedFrames", 0},
				{"playbackDropouts", m_playback.dropouts()}, {"processing", processing}, {"lost", std::move(lost)},
				{"failed", m_failed}, {"testSignal", testSignal}, {"prefetch", prefetchStatus()}};
		}
		const audio::DeviceFormat& format = m_device->format();
		const audio::DeviceLatency latency = m_device->latency();
		Json device = toJson(m_device->info());
		const std::string silenceReason = m_device->silenceReason();
		const std::string missingInputReason = m_device->missingInputReason();
		device.update({{"backend", m_backend}, {"sampleRate", format.sampleRate}, {"blockSize", format.blockSize},
			{"inputChannels", format.inputChannels}, {"outputChannels", format.outputChannels},
			{"inputLatency", latency.input}, {"outputLatency", latency.output}, {"recordShift", m_recordShift},
			{"adjustRecordLatency", m_adjustRecordLatency},
			{"recordOffset", m_recordOffset.load(std::memory_order_relaxed)}, {"directMonitoring", m_directMonitoring},
			{"externallyClocked", m_parameters.value("externallyClocked", false)}, {"projectSampleRate", projectRate},
			{"sampleRateMismatch", format.sampleRate != projectRate},
			{"silenceReason", silenceReason.empty() ? Json(nullptr) : Json(silenceReason)},
			{"missingInputReason", missingInputReason.empty() ? Json(nullptr) : Json(missingInputReason)}});
		return {{"device", std::move(device)}, {"running", m_device->running()}, {"position", m_device->position()},
			{"projectSampleRate", projectRate}, {"recordBitDepth", recordBitDepth},
			{"capturedFrames", m_dummy != nullptr ? m_dummy->capturedFrames() : 0},
			{"droppedFrames", m_dummy != nullptr ? m_dummy->droppedFrames() : 0},
			{"playbackDropouts", m_playback.dropouts()}, {"processing", processing}, {"lost", std::move(lost)},
			{"failed", m_failed}, {"testSignal", testSignal}, {"prefetch", prefetchStatus()}};
	}

	bool AudioEngine::stereoMainMix() const
	{
		const std::vector<RenderBus>& busses = m_snapshots.latest().busses;
		return std::any_of(
			busses.begin(), busses.end(), [](const RenderBus& bus) { return bus.mainMix && playsTestSignal(bus); });
	}

	void AudioEngine::publishPerformance(const PerformanceData& data)
	{
		m_performance.writeBuffer() = data;
		m_performance.publish();
	}

	void AudioEngine::clearPerformance()
	{
		m_meter = PerformanceMeter();
		m_resetPerformance.store(false, std::memory_order_release);
		m_deviceOverloadsBefore = m_device ? m_device->overloads() : 0;
		m_deviceOverloadsKept = 0;
		m_overloadsSeen = m_deviceOverloadsBefore;
		publishPerformance(PerformanceData{});
	}

	void AudioEngine::resetSideMeasurements()
	{
		m_diskDropoutsBefore = m_playback.dropouts();
		if (m_slots)
			m_slots->resetPeakLoads();
	}

	Json AudioEngine::resetPerformance()
	{
		// Read once, so that a dropout reported meanwhile counts in the measurement that ends or in the new one.
		const uint64_t deviceOverloads = m_device ? m_device->overloads() : 0;
		Json ended = performance(deviceOverloads);
		m_deviceOverloadsBefore = deviceOverloads;
		m_deviceOverloadsKept = 0;
		resetSideMeasurements();
		if (m_device && m_device->running())
		{
			m_resetPerformance.store(true, std::memory_order_release); // the audio thread owns the meter
		}
		else
		{
			m_resetPerformance.store(false, std::memory_order_release);
			m_meter.reset();
			publishPerformance(m_meter.data());
		}
		return ended;
	}

	Json AudioEngine::performance()
	{
		return performance(m_device ? m_device->overloads() : 0);
	}

	Json AudioEngine::performance(uint64_t deviceOverloads)
	{
		m_performance.update();
		const PerformanceData& data = m_performance.readBuffer();
		Json threads = Json::array();
		for (size_t t = 0; t < data.threads; ++t)
			threads.push_back(data.threadLoad[t]);
		Json prefetchThreads = Json::array();
		for (size_t t = 0; t < data.prefetchThreads; ++t)
			prefetchThreads.push_back(data.prefetchThreadLoad[t]);
		const uint64_t dropouts = m_deviceOverloadsKept + (deviceOverloads - m_deviceOverloadsBefore);
		const audio::DeviceFormat format = m_device ? m_device->format() : audio::DeviceFormat{};
		const uint32_t blockSize = m_device ? format.blockSize : 0;
		return {{"load", data.load}, {"average", data.average()}, {"peak", data.peak},
			{"overloads", data.overloads + dropouts}, {"deviceOverloads", dropouts}, {"cycles", data.cycles},
			{"threads", threads}, {"prefetchLoad", data.prefetchLoad()},
			{"prefetchThreads", std::move(prefetchThreads)}, {"prefetchDropouts", data.prefetchDropouts},
			{"jitter", data.jitter}, {"maxJitter", data.maxJitter}, {"diskLoad", m_playback.diskLoad()},
			{"diskDropouts", m_playback.dropouts() - m_diskDropoutsBefore}, {"blockSize", blockSize},
			{"deadline", m_device ? blockSize / format.sampleRate : 0.0}};
	}

	Json AudioEngine::performanceHistory(const Json& parameters) const
	{
		const uint64_t end = m_performanceHistory.end();
		Json slices = Json::array();
		for (const PerformanceSlice& slice : m_performanceHistory.since(parameters.value("since", uint64_t{0}), end))
			slices.push_back({{"seconds", slice.seconds}, {"load", slice.load}, {"peak", slice.peak},
				{"jitter", slice.jitter}, {"overloads", slice.overloads}, {"prefetchLoad", slice.prefetchLoad},
				{"prefetchDropouts", slice.prefetchDropouts}});
		return {{"next", end}, {"slices", std::move(slices)}};
	}

	std::optional<Json> AudioEngine::slotLoad(ObjectId slot) const
	{
		const std::shared_ptr<plugins::PluginSlot> processor =
			m_device && m_slots && m_constrainedOff.count(slot) == 0 ? m_slots->processor(slot) : nullptr;
		if (processor == nullptr)
			return std::nullopt;
		const PluginLoad& load = processor->processingLoad();
		return Json{{"load", load.load()}, {"peak", load.peak()}};
	}

	void AudioEngine::registerCommands(Engine& engine)
	{
		m_engine = &engine;
		m_slots = std::make_unique<plugins::SlotInstances>(
			engine.pluginHosts(),
			[this]
			{
				if (!m_updatingPlugins.exchange(true))
					m_engine->post(
						"audio.updatePlugins", Json::object(), [this](const Result&) { m_updatingPlugins = false; });
			},
			[this](uint64_t generation)
			{ return m_started.load(std::memory_order_acquire) >= generation || !m_deviceRunning; },
			plugins::SlotInstances::Factory{}, remoteFactory(), &m_parameterChanges,
			[this](const std::string& plugin) { return m_engine->pluginManager().ref(plugin).has_value(); });
		// A failed command's events go nowhere: if it closed the device or opened it again before it failed, clients
		// still learn the status it left.
		const auto announcingFailure = [this](const std::function<void()>& change)
		{
			const uint64_t closed = m_closed;
			try
			{
				change();
			}
			catch (...)
			{
				if (m_closed != closed)
					m_engine->broadcast("audio.changed", status());
				announceSlots(nullptr); // e.g. noDevice, if it closed the device
				throw;
			}
		};
		engine.registerCommand(
			{"plugin.finishPresetDiscovery", 1,
				"Internal preset discovery job completion: stores a plugin's preset list in the cache under its id and "
				"file modification time and size and announces plugin.presetsChanged with the plugin id. Engine-posted "
				"work only.",
				Json::parse(R"({"type": "object", "additionalProperties": false,
					"required": ["plugin", "modified", "size", "presets"],
					"properties": {"plugin": {"type": "string", "minLength": 1}, "modified": {"type": "integer"},
						"size": {"type": "integer", "minimum": 0},
						"presets": {"type": "array", "items": {"type": "object", "additionalProperties": false,
							"required": ["name", "location", "key", "category", "flags"],
							"properties": {"name": {"type": "string"}, "location": {"type": "string"},
								"key": {"type": "string"}, "category": {"type": "string"},
								"flags": {"type": "integer", "minimum": 0, "maximum": 7}}}}}})"),
				Json::parse(R"({"type": "object", "additionalProperties": false, "required": ["plugin"],
					"properties": {"plugin": {"type": "string"}}})"),
				false},
			[this](CommandContext& context)
			{
				require(context.internal(), "only a preset discovery job can finish it");
				const Json& parameters = context.parameters();
				const std::string plugin = parameters.at("plugin").get<std::string>();
				const int64_t modified = parameters.at("modified").get<int64_t>();
				const uint64_t size = parameters.at("size").get<uint64_t>();
				std::vector<plugin::PresetInfo> presets;
				for (const Json& item : parameters.at("presets"))
				{
					plugin::PresetInfo info;
					info.name = item.at("name").get<std::string>();
					info.location = item.at("location").get<std::string>();
					info.key = item.at("key").get<std::string>();
					info.category = item.at("category").get<std::string>();
					info.flags = item.at("flags").get<uint32_t>();
					presets.push_back(std::move(info));
				}
				PluginPresetEntry& entry = m_pluginPresets[PluginPresetKey{plugin, modified, size}];
				entry.presets = std::move(presets);
				entry.ready = true;
				context.emit("plugin.presetsChanged", {{"plugin", plugin}});
				return Json{{"plugin", plugin}};
			});
		engine.registerCommand(
			{"audio.devices", 1,
				"The audio backends of this build, the preferred one first, and the devices each has now: their ids, "
				"names, channel names, sample rates, block sizes, clock sources (and the current one), whether the "
				"driver has a control panel, whether it can monitor inputs directly (canMonitorDirectly), and whether "
				"the device is available. An unavailable device, e.g. one whose hardware isn't connected, has an "
				"unavailableReason; audio.setDevice still tries it. Some backends only learn that by opening or "
				"starting the device (ASIO). A backend that can't list its devices has an error instead.",
				noParameters(), Json::parse(R"({"type": "object", "properties": {"backends": {"type": "array"}},
					"required": ["backends"]})"),
				true},
			[this](CommandContext&) { return devices(); });
		const Json deviceSchema = Json::parse(R"({"type": "object", "additionalProperties": false, "properties": {
					"backend": {"type": "string"}, "device": {"type": "string"}, "clockSource": {"type": "string"},
					"sampleRate": {"type": "number"}, "blockSize": {"type": "integer"},
					"recordShift": {"type": "integer"}, "adjustRecordLatency": {"type": "boolean"},
					"directMonitoring": {"type": "boolean"},
					"externallyClocked": {"type": "boolean"},
					"inputChannels": {"type": "integer"}, "outputChannels": {"type": "integer"},
					"captureSeconds": {"type": "number"}, "inputLatency": {"type": "integer"},
					"outputLatency": {"type": "integer"}, "loopback": {"type": "boolean"},
					"input": {"type": "object", "additionalProperties": false, "required": ["processor"],
						"properties": {"processor": {"type": "string"}, "parameters": {"type": "object"}}},
					"start": {"type": "boolean"}, "fallBackToDummy": {"type": "boolean"},
					"remember": {"type": "boolean"}}})");
		engine.registerCommand(
			{"audio.setDevice", 1,
				"Replaces the audio device. backend: one from audio.devices, by default \"dummy\"; empty for the "
				"platform's default backend, whose default device the OS plays on (wasapi, coreaudio or pipewire), or "
				"the preferred one if this build lacks it. device: its id, by default the backend's default device. "
				"sampleRate: by default the project's if the device supports it, otherwise the driver's current rate; "
				"when the project's sample rate changes, the device follows it where it can. externallyClocked: the "
				"hardware takes its clock from an external source, which sets its rate: the device neither opens at "
				"the project's rate nor follows it, and plays faster or slower where they differ (sampleRateMismatch "
				"in audio.get). blockSize: by default "
				"the driver's preferred size. clockSource: a name from the device's clockSources. The device starts "
				"at position 0, running if start says so, by default if the device it replaces ran (or, lost, was to "
				"start again), or if the last audio.setDevice failed to run one it was to start. Another backend's "
				"device is closed before the new one opens, since drivers often allow only one; if opening fails, "
				"there is no device, and if starting fails, the device stays open and stopped. With fallBackToDummy, "
				"a device that can't be opened or started is tried once more and then replaced by a fallback: with "
				"the user setting audio.fallbackDevice default, the backend's default device unless that is the one "
				"that failed, otherwise or if that fails too the dummy device without capture memory; at the "
				"sampleRate and blockSize asked for, started if start says so. audio.fallback says what failed and "
				"which device plays instead (failed and device in its data), and failed in audio.get says what failed "
				"and why, until another audio.setDevice replaces that fallback; while the dummy device is the "
				"fallback, "
				"audio.reset tries the device that failed again. The "
				"windowed app opens its device like that. remember: "
				"once the device runs as asked (not the fallback), saves backend and device as given as the user "
				"settings audio.backend and audio.device, which the windowed app opens when it starts, and sends "
				"settings.changed.\n"
				"Recorded input goes where the transport played the device's input + output latency before it "
				"arrived, so what is played along to or looped back lines up with what played (recordOffset in "
				"audio.get); adjustRecordLatency (Adjust for Record Latency, on by default) adds the main mix's path "
				"latency, the plugin and strip latency that delays playback, so recordings line up with what the "
				"performer heard, and makes up for the latency of an input bus's own limiter. recordShift (frames, "
				"-65536 to 65536) moves recordings that much later, for drivers "
				"that report their latency wrong. captureSeconds (0 to 600, by default 0, or 60 for the dummy device) "
				"keeps "
				"that much of what the inputs record in memory for audio.captureInput, e.g. for a loopback test. "
				"directMonitoring: the driver monitors audio tracks' inputs itself, "
				"without the engine's latency, for tracks that play into an output bus (canMonitorDirectly in "
				"audio.devices says which can); their fader and pan set its level and position, automation doesn't "
				"reach it.\n"
				"The dummy device has no hardware: its output is captured in memory (audio.capture) and it renders "
				"offline (audio.render). It supports 44100, 48000, 88200, 96000, 176400 and 192000 Hz "
				"and opens with any rate from 8000 Hz. Its defaults: 48000 Hz, blocks of 256 frames, 2 inputs, 2 "
				"outputs "
				"(inputChannels, outputChannels), 60 s of capture (captureSeconds, also of its output). Its input is "
				"silent, or a "
				"built-in generator (see processor.list) with parameters by name. It reports inputLatency and "
				"outputLatency (frames, 0 to 65536, default 0); with loopback its inputs carry its outputs back that "
				"much later, as a cable from each output to the input of the same number would, which needs at least "
				"a block. It monitors directly by adding inputs to its outputs.\n"
				"Sends audio.changed, and plugin.changed for the slots whose plugin's status changed, e.g. to "
				"noDevice, also "
				"when it fails after closing the old device.",
				deviceSchema, statusSchema(), false},
			[this, announcingFailure](CommandContext& context)
			{
				announcingFailure(
					[this, &context] { replaceDevice(context, context.parameters(), nullptr, true, true); });
				Json result = status();
				context.emit("audio.changed", result);
				announceSlots(&context);
				return result;
			});
		Json settingsSchema = deviceSchema;
		for (const char* key : {"backend", "device", "start", "fallBackToDummy", "remember"})
			settingsSchema.at("properties").erase(key);
		engine.registerCommand(
			{"audio.set", 1,
				"Changes the audio device's settings and keeps the others: the parameters of audio.setDevice except "
				"backend, device, start, fallBackToDummy and remember, e.g. sampleRate, blockSize, clockSource, "
				"recordShift, adjustRecordLatency or directMonitoring. The device opens again with them, as for "
				"audio.reset, and runs on if "
				"it ran. If it can't open with them, "
				"it opens again with the settings it had and the command fails; if those fail too, there is no device. "
				"sampleRate and blockSize are saved as the user settings audio.sampleRate and audio.blockSize, which "
				"the windowed app opens its device with when it starts. "
				"Fails while a fallback plays for a lost device (see audio.reset). "
				"Sends audio.changed, and plugin.changed for the slots whose plugin's status changed, also when it "
				"fails "
				"after the device closed: with the device opened again with "
				"its old settings, at position 0, or with none.",
				settingsSchema, statusSchema(), false},
			[this, announcingFailure](CommandContext& context)
			{
				announcingFailure(
					[this, &context]
					{
						set(context.parameters());
						Json values = Json::object();
						const Json& parameters = context.parameters();
						if (parameters.contains("sampleRate"))
							values["audio.sampleRate"] = m_device->format().sampleRate;
						if (parameters.contains("blockSize"))
							values["audio.blockSize"] = m_device->format().blockSize;
						if (!values.empty())
							m_engine->setSettings(context, values);
					});
				Json result = status();
				context.emit("audio.changed", result);
				announceSlots(&context);
				return result;
			});
		engine.registerCommand(
			{"audio.ports", 1,
				"The audio device's ports by name, in order, each with the name it is shown as and whether it is "
				"visible (audio.setPort), the busses and cue mixes that use it (busses and cueMixes: their ids) and "
				"the enabled control room's channels that do (controlRoom: their names); "
				"each bus's (bus) and cue mix's (cue) ports on this device, null where it has none (a child bus's are "
				"its parent's); and the missing ports: port names that busses and cue mixes use but the device doesn't "
				"have, with those busses and cue mixes. bus.remapPorts re-routes them. beyondDevice: busses without "
				"ports of their own (consecutive ports in bus order) "
				"whose channels run past the device's ports, with those channels, which are silent; bus.set gives "
				"them ports. mainMix: the id of the main mix bus, null without one. Without a device there are no "
				"ports.",
				noParameters(), Json::parse(R"({"type": "object", "properties": {"inputs": {"type": "array"},
					"outputs": {"type": "array"}, "busses": {"type": "array"}, "cueMixes": {"type": "array"},
					"missing": {"type": "array"},
					"beyondDevice": {"type": "array"}, "mainMix": {"type": ["integer", "null"]}},
					"required": ["inputs", "outputs", "busses", "cueMixes", "missing", "beyondDevice", "mainMix"]})"),
				true},
			[this](CommandContext&) { return ports(); });
		engine.registerCommand(
			{"audio.setPort", 1,
				"Changes how a port of the audio device is shown, given by whether it is an input and its system name "
				"(name in audio.ports). showAs: the name routing menus show; empty shows the system name. visible: "
				"whether routing menus offer it; busses and cue mixes on a hidden port keep it. The settings are kept "
				"per device "
				"in the user setting audio.portSettings, so they come back with the device, also after a restart. "
				"Returns the port as audio.ports lists it. If that changes the setting, sends audio.ports as the event "
				"audio.portsChanged, as settings.set and settings.reset on audio.portSettings do.",
				Json::parse(R"({"type": "object", "additionalProperties": false, "required": ["input", "name"],
					"properties": {"input": {"type": "boolean"}, "name": {"type": "string"},
					"showAs": {"type": "string"}, "visible": {"type": "boolean"}}})"),
				Json::parse(R"({"type": "object", "properties": {"name": {"type": "string"},
					"showAs": {"type": "string"}, "visible": {"type": "boolean"}, "busses": {"type": "array"},
					"cueMixes": {"type": "array"}},
					"required": ["name", "showAs", "visible", "busses", "cueMixes"]})"),
				false},
			[this, &engine](CommandContext& context) { return setPort(engine, context); });
		engine.registerCommand(
			{"audio.setProcessing", 1,
				"Multi-processing: threads is how many threads process the graph, the audio thread included (1 to 64; "
				"default: half the hardware threads, about one per core). Independent tracks then run in parallel; "
				"the output is the same for any number of threads. The device must be stopped. activeThreads in the "
				"result is how many process, and limitedBy why that is fewer: multiProcessing is off, the hardware has "
				"fewer threads, worker threads didn't get real-time priority (on Linux: no real-time privileges and no "
				"rtkit), or the system refused to start them (system). Fails, keeping the previous settings, if "
				"threads can't be started.",
				Json::parse(R"({"type": "object", "additionalProperties": false, "properties": {
					"multiProcessing": {"type": "boolean"}, "threads": {"type": "integer"}}})"),
				statusSchema(), false},
			[this](CommandContext& context)
			{
				setProcessing(context.parameters());
				Json result = status();
				context.emit("audio.changed", result);
				return result;
			});
		const Json performanceSchema = Json::parse(R"({"type": "object", "properties": {"load": {"type": "number"},
				"peak": {"type": "number"}, "overloads": {"type": "integer"}, "deviceOverloads": {"type": "integer"},
				"cycles": {"type": "integer"}, "threads": {"type": "array", "items": {"type": "number"}},
				"prefetchLoad": {"type": "number"}, "prefetchThreads": {"type": "array", "items": {"type": "number"}},
				"prefetchDropouts": {"type": "integer"},
				"average": {"type": "number"}, "jitter": {"type": "number"}, "maxJitter": {"type": "number"},
				"diskLoad": {"type": "number"}, "diskDropouts": {"type": "integer"}, "blockSize": {"type": "integer"},
				"deadline": {"type": "number"}},
				"required": ["load", "average", "peak", "overloads", "deviceOverloads", "cycles", "threads", "jitter",
					"maxJitter", "prefetchLoad", "prefetchThreads", "prefetchDropouts", "diskLoad", "diskDropouts",
					"blockSize", "deadline"]})");
		engine.registerCommand(
			{"audio.performance", 1,
				"Performance data for the performance monitor. Loads are the share of a block's duration spent "
				"processing it, so above 1 the device drops out. load: averaged over about 0.3 s; average: that of all "
				"blocks together; peak: the highest block; overloads: blocks above 1 plus deviceOverloads, the "
				"dropouts the driver reported, also those "
				"it recovers from with a reset (a block that was both counts twice; a reset after a settings change "
				"counts nothing); cycles: blocks measured; "
				"threads: the load of each processing thread, the audio thread first; prefetchLoad: the load of the "
				"threads that process ahead of the device (the setting audio.prefetch), which load leaves out: the "
				"share of their time that they spend processing, averaged over about 0.3 s, so at 1 they have none "
				"left, and prefetchThreads: that of each, 0 where nothing can be processed ahead, and empty while the "
				"setting is off; prefetchDropouts: blocks of a channel or bus that were silent because such a thread "
				"was late; jitter: how far the time "
				"between two blocks' starts is off the block's duration, in seconds, averaged over about 0.3 s, and "
				"maxJitter: the most. Average, peak, overloads, prefetchDropouts, cycles, maxJitter and diskDropouts "
				"count since the last audio.resetPerformance, also across audio.reset; everything starts over with a "
				"new device or new processing threads. "
				"diskLoad: how far the disk stream furthest behind has run empty, 0 to 1; diskDropouts: frames of "
				"audio track playback that were silent because a disk stream was late. blockSize: the device's "
				"block size in frames and deadline: how long it plays, in seconds, which processing it may take; 0 "
				"without a device.",
				noParameters(), performanceSchema, true},
			[this](CommandContext&) { return performance(); });
		engine.registerCommand(
			{"audio.performanceHistory", 1,
				"The processing load over time, for the performance monitor's graph: slices of about 0.05 s of "
				"blocks, or a longer block, from the oldest to the newest, of the last minute of processing or "
				"more, as slices are longer where blocks don't fit into them evenly. "
				"Each has seconds: how long its blocks play; load: their load together; peak: the highest of a "
				"block; jitter: the highest period jitter, in seconds; overloads: the dropouts in it, as "
				"audio.performance counts them; prefetchLoad and prefetchDropouts: as there, of the slice's blocks. "
				"Slices are counted from 0 on, across resets and devices: next is the "
				"number of the one after the newest, to pass as since the next time for those that came meanwhile.",
				Json::parse(R"({"type": "object", "additionalProperties": false, "properties": {
					"since": {"type": "integer", "minimum": 0}}})"),
				Json::parse(R"({"type": "object", "required": ["next", "slices"], "properties": {
					"next": {"type": "integer"},
					"slices": {"type": "array", "items": {"type": "object",
						"required": ["seconds", "load", "peak", "jitter", "overloads", "prefetchLoad",
							"prefetchDropouts"], "properties": {
						"prefetchLoad": {"type": "number"}, "prefetchDropouts": {"type": "integer"},
						"seconds": {"type": "number"}, "load": {"type": "number"}, "peak": {"type": "number"},
						"jitter": {"type": "number"}, "overloads": {"type": "integer"}}}}}})"),
				true},
			[this](CommandContext& context) { return performanceHistory(context.parameters()); });
		engine.registerCommand(
			{"audio.simulateOverload", 1,
				"Only the dummy device: simulates its driver reporting a dropout, which audio.performance counts in "
				"deviceOverloads and overloads. Returns the performance data, as audio.performance does.",
				noParameters(), performanceSchema, false},
			[this](CommandContext&)
			{
				require(m_device != nullptr, "there is no audio device; set one with audio.setDevice");
				require(m_dummy != nullptr, "only the dummy device simulates overloads");
				m_dummy->reportOverload();
				return performance();
			});
		engine.registerCommand(
			{"audio.resetPerformance", 1,
				"Starts a new performance measurement, like clicking the overload indicator: clears the peak, the "
				"average, the overloads, prefetchDropouts, the cycles, maxJitter, the disk dropouts and the peaks of "
				"plugin.performance; the averaged loads and the history go on. Immediately while the device is "
				"stopped, otherwise with its next block. Returns the measurement that ended, as audio.performance "
				"does, and sends it as the event audio.performanceReset.",
				noParameters(), performanceSchema, false},
			[this](CommandContext& context)
			{
				Json result = resetPerformance();
				context.emit("audio.performanceReset", result);
				return result;
			});
		engine.registerCommand(
			{"audio.get", 1,
				"The audio device (its backend, id, name, format, channel names, latencies in frames, clock source, "
				"whether it has a control panel, whether it can monitor directly and does (directMonitoring), the "
				"record shift and the record offset: inputLatency + outputLatency + the main mix's path latency while "
				"adjustRecordLatency is on - recordShift, from 0 to 196608), "
				"whether it runs, how many frames it has processed and, if it is the dummy device, captured, how many "
				"frames "
				"of audio track playback were silent because a disk stream "
				"was late, and the processing threads (see audio.setProcessing). projectSampleRate is the project's "
				"sample rate, also in device, where sampleRateMismatch says that the device runs at another one, as "
				"it doesn't support the project's, was asked for another or is externallyClocked, and plays faster or "
				"slower, and silenceReason why a running device plays silence (e.g. a PipeWire graph that another "
				"client holds at "
				"another rate), or null, which sends audio.changed when it changes; missingInputReason says why the "
				"device opened without inputs although it should have some (the default device on Windows, when its "
				"input can't be opened), or null; a new project "
				"sample rate sends audio.changed. recordBitDepth is the project's (see project.set), for the record "
				"format; a new one also sends audio.changed. lost: the device that went away (its backend, device id, "
				"its name "
				"while it was open, the reason it can't be opened and whether it ran and restarts), while the engine "
				"waits for it to return (see audio.reset); otherwise null. While a device is lost, device is the "
				"fallback that plays meanwhile (the user setting audio.fallbackDevice), or null. prefetch: how "
				"tracks', "
				"groups', effect channels' and busses' strips are processed ahead of the device: level (the user "
				"setting "
				"audio.prefetch), latency (how many frames ahead that is, 0 with off, and so how much later changes of "
				"these strips are heard), latencies (that of each level on this device), channels (on how many "
				"channels "
				"and busses strips may run ahead now) and dropouts (the blocks of a chain that played silence because "
				"processing it ahead took too long).",
				noParameters(), statusSchema(), true},
			[this](CommandContext&) { return status(); });
		engine.registerCommand(
			{"audio.reset", 1,
				"Opens the audio device again with the same settings and restarts it if it ran; while the dummy device "
				"plays for a device that audio.setDevice couldn't use (failed in audio.get), it tries that device "
				"again as audio.setDevice with fallBackToDummy would, and the dummy device again with its own settings "
				"if it still can't be used; the measurements start anew as they do there. Drivers ask for this "
				"when their settings change, e.g. in their control panel, or when their device goes away; the engine "
				"then resets on its own. A device that can't be opened, e.g. because it was unplugged, or that ran "
				"and opens but doesn't start again, is lost (lost in audio.get): the engine goes on without it and "
				"tries again about every half second until it opens (audio.reconnect), then restarts it if it ran, "
				"so playback goes on where it stopped; audio.start and audio.stop meanwhile decide whether it does. A "
				"recording or a count-in ends, keeping the take up to then, when the device is lost, and when the "
				"reset opens another input than the one that recorded, e.g. of a new default device, or none. With "
				"the user setting "
				"audio.fallbackDevice, a fallback device plays meanwhile and the engine switches back once the lost "
				"device opens; a reset while one plays tries the lost device and opens the fallback again if that "
				"fails. audio.setDevice ends the wait. The "
				"performance measurement goes on across a reset, which itself counts nothing: a driver that resets "
				"because of a dropout reports the dropout (see audio.performance). A reset that loses the device ends "
				"the measurement. Sends audio.changed when the device closes, opens or is lost, except for a reset "
				"while a fallback plays that fails as the last try did and opens the same fallback again, which "
				"changes nothing; and plugin.changed for the slots whose plugin's status changed.",
				noParameters(), statusSchema(), false},
			[this, announcingFailure](CommandContext& context)
			{
				bool changed = false;
				if (m_failed.is_object() && m_dummy != nullptr && !m_lost)
				{
					// The dummy device plays for a device that couldn't be used: try that one again, and the dummy
					// device if it still can't, running as it did and with its own settings, which audio.set may
					// have changed meanwhile. A backend's default device that plays instead resets as a device does
					// when its driver asks.
					Json parameters = m_failedParameters;
					parameters["fallBackToDummy"] = true;
					parameters["start"] = m_device->running();
					const Json dummy = m_parameters;
					announcingFailure([this, &context, &parameters, &dummy]
						{ replaceDevice(context, std::move(parameters), dummy, false, false); });
					changed = true;
				}
				else
				{
					announcingFailure([this, &changed] { changed = reset(); });
				}
				Json result = status();
				if (changed)
					context.emit("audio.changed", result);
				announceSlots(&context);
				return result;
			});
		engine.registerCommand(
			{"audio.reconnect", 1,
				"Tries once to open the lost audio device again (lost in audio.get), as audio.reset does; does nothing "
				"unless a device is lost. While one is, the engine runs it on its own about every half second, one "
				"try at a time. While a fallback device plays, it tries only once the backend lists the lost device "
				"as available again, so that the fallback isn't interrupted, or every few seconds if the backend "
				"learns only by opening it whether it is there (ASIO). A listed device that still doesn't open is "
				"tried less often, up to every few seconds, until the backend's device list changes. While a "
				"recording, one that waits for where it starts, a count-in, or playback that will punch in runs on "
				"the fallback, it doesn't try, as that would cut, end or prevent the recording, but does so at once "
				"after the recording's last input has come in; audio.reset still tries. Tries that "
				"find the device still gone change nothing and are left out of engine.commandLog. Sends audio.changed "
				"when the device opens or a try fails for another reason than the last one (lost.reason), and "
				"plugin.changed for the slots whose plugin's status changed.",
				noParameters(), statusSchema(), false},
			[this, announcingFailure](CommandContext& context)
			{
				bool changed = false;
				announcingFailure([this, &changed] { changed = reconnect(); });
				Json result = status();
				if (changed)
					context.emit("audio.changed", result);
				else
					context.leaveOutOfLog();
				announceSlots(&context); // also after a try that opened the fallback again
				return result;
			});
		engine.registerCommand(
			{"audio.updatePlugins", 1,
				"Builds the processing graph again with the plugins of the slots as they are now. The engine runs it "
				"on "
				"its own when a plugin is ready after it was loaded or activated, failed, asked to be restarted or "
				"asked for a parameter rescan, when a scan found a plugin that a slot couldn't get before, when a "
				"scan starts or ends while a slot waits for a plugin the engine doesn't know, or when "
				"the keys an instrument names changed; a "
				"slot's audio passes its plugin unchanged until then. Also when a plugin marked its state as changed, "
				"which counts as a change of the project (project.revision's modified). Emits "
				"plugin.changed for the slots whose plugin's status changed, plugin.sideChainInputsChanged when the "
				"loaded plugins with several side-chain inputs or their names changed, and plugin.problemsChanged when "
				"other plugins couldn't be loaded than before or all plugins have been tried. Each list "
				"plugin.parameters then gets carries the generation of the slot's plugin instance it came from. "
				"Left out of engine.commandLog.",
				noParameters(), {{"type", "object"}}, false},
			[this](CommandContext& context)
			{
				// Reset before the rebuild: a plugin that gets ready during it posts again.
				m_updatingPlugins = false;
				if (m_device)
				{
					rebuild();
					announceSlots(&context);
				}
				if (m_slots->takeStateDirty() && m_pluginStateChanged)
					m_pluginStateChanged();
				// What the plugins that are now made or asked for a rescan report of their parameters, for
				// parameter.list and automation (#70). Posted after this command, so a client that reacts to
				// plugin.changed reads them.
				const std::map<uint64_t, uint32_t> rescans = m_slots->takeRescans();
				Json slots = Json::array();
				const RenderSnapshot& snapshot = m_engine->renderSnapshots().latest();
				forEachSlot(snapshot,
					[&](ObjectId /*owner*/, const RenderSlot& slot)
					{
						const std::vector<plugins::PluginParameter> parameters = m_slots->pluginParameters(slot.id);
						const bool rescanned = rescans.count(slot.id) != 0;
						if (parameters.empty() && !rescanned)
							return;
						Json entry = {{"slot", slot.id}, {"generation", m_slots->slotGeneration(slot.id)},
							{"parameters", reportedParametersJson(parameters)}};
						if (rescanned)
							entry["rescan"] = true;
						slots.push_back(std::move(entry));
					});
				// The instrument slot of each channel has the channel's id (#73).
				for (const RenderChannel& channel : snapshot.channels)
				{
					if (!channel.instrumentSlot)
						continue;
					const uint64_t slot = channel.instrumentSlot->id;
					const std::vector<plugins::PluginParameter> parameters = m_slots->pluginParameters(slot);
					const bool rescanned = rescans.count(slot) != 0;
					Json noteNames = Json::array();
					for (const plugin::NoteName& each : m_slots->noteNames(slot))
						noteNames.push_back({{"key", each.key}, {"name", each.name}});
					Json noteExpressions = Json::array();
					for (const plugin::NoteExpressionInfo& each : m_slots->noteExpressions(slot, channel.instrument))
						noteExpressions.push_back(noteExpressionJson(each));
					// A plugin that runs may have none, also as it took its names back.
					const std::string made = m_slots->status(slot);
					if (parameters.empty() && !rescanned && noteNames.empty() && noteExpressions.empty() &&
						made != "active" && made != "inactive")
						continue;
					Json entry = {{"slot", slot}, {"generation", m_slots->slotGeneration(slot)},
						{"parameters", reportedParametersJson(parameters)}, {"noteNames", std::move(noteNames)},
						{"noteExpressions", std::move(noteExpressions)}};
					if (rescanned)
						entry["rescan"] = true;
					slots.push_back(std::move(entry));
				}
				m_engine->post("plugin.parameters", {{"slots", std::move(slots)}});
				context.leaveOutOfLog();
				return Json::object();
			});
		engine.registerCommand(
			{"audio.updateSamples", 1,
				"Hands the samples of sampler tracks that were read since to the samplers that wait for them. The "
				"engine reads a sampler's sample on a thread of its own when it changes or a project loads, and runs "
				"this on its own once the file is read; until then the sampler plays the sample before, or nothing. "
				"Starting playback and offline renders wait for the samples. Left out of engine.commandLog.",
				noParameters(), {{"type", "object"}}, false},
			[this](CommandContext& context)
			{
				// Reset first: a file read meanwhile posts again.
				m_updatingSamples = false;
				updateSamples();
				context.leaveOutOfLog();
				return Json::object();
			});
		engine.registerCommand(
			{"audio.updateWarps", 1,
				"Hands sampler tracks the time-stretched samples of warped playback that are ready. The engine "
				"stretches a warped sample on a thread of its own when the warp settings or the project tempo change, "
				"and runs this on its own once a stretch is done; until then the sampler plays the sample before. "
				"Offline renders wait for the stretches. Left out of engine.commandLog.",
				noParameters(), {{"type", "object"}}, false},
			[this](CommandContext& context)
			{
				// Reset first: a stretch finished meanwhile posts again.
				m_updatingWarps = false;
				updateWarps();
				context.leaveOutOfLog();
				return Json::object();
			});
		engine.registerCommand(
			{"audio.simulateDeviceLoss", 1,
				"Only the dummy device: simulates its hardware being unplugged (connected false) and its driver "
				"asking for a reset, after which the device is lost (see audio.reset), or plugged in again (connected "
				"true), after which the engine opens it again on its own. While it is unplugged, audio.setDevice "
				"can't open it either. The dummy device as a fallback (audio.fallbackDevice) can't be unplugged: while "
				"it plays for another backend's lost device, connected false fails.",
				Json::parse(R"({"type": "object", "additionalProperties": false, "required": ["connected"],
					"properties": {"connected": {"type": "boolean"}}})"),
				statusSchema(), false},
			[this](CommandContext& context)
			{
				if (context.parameters().at("connected").get<bool>())
				{
					m_dummyUnplugged = false; // always, even after another backend replaced the lost dummy device
					return status();
				}
				require(m_dummy != nullptr || (m_lost && m_lost->backend == "dummy"),
					"only the dummy device simulates device loss");
				// Unplugged now, it would stay unplugged once the lost device returned, and audio.setDevice couldn't
				// open it.
				if (m_lost && m_lost->backend != "dummy")
					throw CommandError("the dummy device plays as the fallback for the lost device " + m_lost->name +
						" and can't be unplugged");
				m_dummyUnplugged = true;
				if (m_dummy != nullptr && !m_lost)
					m_dummy->requestReset(); // as a driver does whose device went away
				return status();
			});
		engine.registerCommand(
			{"audio.updateLatency", 1,
				"Reads the audio device's latencies and silenceReason again and places recordings by the new record "
				"offset (see audio.get); a running device keeps running and switches at its next block. Drivers that "
				"learn their latency after the device opens, or whose latency changes with the graph, report the "
				"change, as they do when they start or stop playing silence; the engine then runs this on its own. "
				"Only for the dummy device, and only while it is stopped: "
				"inputLatency and "
				"outputLatency (default: as they are) first change what it reports, and with loopback its round "
				"trip, as such a driver's would. Sends audio.changed if anything changed.",
				Json::parse(R"({"type": "object", "additionalProperties": false, "properties": {
					"inputLatency": {"type": "integer"}, "outputLatency": {"type": "integer"}}})"),
				statusSchema(), false},
			[this](CommandContext& context)
			{
				const bool changed = updateLatency(context.parameters());
				Json result = status();
				if (changed)
					context.emit("audio.changed", result);
				return result;
			});
		engine.registerCommand(
			{"audio.controlPanel", 1,
				"Opens the control panel of the audio device's driver. Changes made there may reset the device.",
				noParameters(), statusSchema(), false},
			[this](CommandContext&)
			{
				require(m_device != nullptr, "there is no audio device; set one with audio.setDevice");
				require(m_device->info().controlPanel, "the audio device has no control panel");
				m_device->openControlPanel();
				return status();
			});
		engine.registerCommand(
			{"audio.testSignal", 1,
				"The hub's Play Test Signal (reference manual p. 122): with enabled, plays a test signal, a 1 kHz "
				"sine at -20 dBFS, on the main mix's device outputs, where the master meter (meter.get's main) "
				"measures it, until it is switched off; also while the transport stands, without changing the "
				"project. Only while a stereo output bus is the main mix: testSignal in audio.get says whether it "
				"plays and whether it is available. Switching it off always works. Sends audio.changed when it "
				"changes.",
				Json::parse(R"({"type": "object", "additionalProperties": false, "required": ["enabled"],
					"properties": {"enabled": {"type": "boolean"}}})"),
				statusSchema(), false},
			[this](CommandContext& context)
			{
				const bool enabled = context.parameters().at("enabled").get<bool>();
				require(!enabled || stereoMainMix(), "the test signal needs a stereo output bus as the main mix");
				const bool changed = m_testSignal.exchange(enabled, std::memory_order_relaxed) != enabled;
				Json result = status();
				if (changed)
					context.emit("audio.changed", result);
				return result;
			});
		engine.registerCommand(
			{"automation.takePluginChanges", 1,
				"Applies what the plugins in the slots changed themselves since the last call, each gesture with an "
				"automation.pluginChanges of its own; when many gestures waited, the last one has the rest. The engine "
				"posts this command when a plugin changed something, and not again while it waits, so that however "
				"much "
				"a plugin sends, a transport command waits for a few commands only (#3172). transport.stop and jumps "
				"apply what waits, too, before they end the write passes. Clients need not call it.",
				CommandInfo{}.parameters, {{"type", "object"}}, false},
			[this](CommandContext& context)
			{
				const std::vector<Json> changes = takePluginChanges();
				for (const Json& change : changes)
					context.call("automation.pluginChanges", change);
				if (changes.empty())
					context.leaveOutOfLog(); // a stop or jump took them before
				return Json::object();
			});
		engine.registerCommand(
			{"audio.render", 1,
				"Offline mode: processes the given number of frames as fast as possible, then returns. Only the dummy "
				"device, and only while it is stopped. First it waits for the samplers' samples to be read, logging a "
				"warning that names the files every 30 s, and fails naming them after 10 minutes. Before each block it "
				"waits up to 30 s for the audio files it plays to be read, and fails naming those that weren't. It "
				"fails too when a file that is there can't be opened or read, or ends before the length its header "
				"gives; one that is missing plays as silence.",
				Json::parse(R"({"type": "object", "additionalProperties": false, "required": ["frames"],
					"properties": {"frames": {"type": "integer"}}})"),
				statusSchema(), false},
			[this](CommandContext& context)
			{
				const auto frames = context.parameters().at("frames").get<int64_t>();
				require(frames >= 0, "frames must not be negative");
				const audio::DummyDevice& device = requireDummy();
				require(!device.running(), "the audio device is running");
				const auto laps = m_transport.laps();
				const auto turns = m_transport.arrangerJumps();
				render(static_cast<uint64_t>(frames));
				if (syncTransport(&context)) // punched in or out, or stopped after a punch out
					context.emit("transport.changed", transportStatus());
				// No cue thread runs offline: what the chord pads' remote keys did applies now.
				if (Json events = padEvents(); !events.is_null())
					context.call("chordPads.remoteInput", {{"events", std::move(events)}});
				// Nor what came in on the quick controls' remote control inputs (#195).
				RemoteEvents remote = remoteControlEvents();
				if (!remote.controlChanges.is_null())
				{
					context.call("quickControl.remoteInput", {{"events", remote.controlChanges}});
					context.call("quickControl.globalRemoteInput", {{"events", std::move(remote.controlChanges)}});
				}
				if (!remote.messages.is_null())
					context.call("genericRemote.remoteInput", {{"events", std::move(remote.messages)}});
				if (!remote.mackie.is_null())
					context.call("mackieControl.remoteInput", {{"events", std::move(remote.mackie)}});
				if (!remote.surfaces.is_null())
					context.call("controllerSurface.remoteInput", {{"events", std::move(remote.surfaces)}});
				// Nor what the slots' plugins changed themselves, which touch automation writes (#70).
				for (const Json& change : takePluginChanges())
					context.call("automation.pluginChanges", change);
				const bool jumped = laps != m_transport.laps() || turns != m_transport.arrangerJumps();
				if (m_waitsForFaderWrites &&
					(m_waitsForFaderWrites() || (jumped && m_programs && !m_programs->latest().faderDelays.empty())))
					context.call("automation.syncLaps");
				Json result = status();
				context.emit("audio.changed", result);
				return result;
			});
		engine.registerCommand(
			{"audio.start", 1,
				"Starts the audio device; the dummy device processes one block per block duration (simulated real "
				"time) until stopped. While the device is lost (see audio.reset), it starts once it returns (restart "
				"in lost), and audio.changed announces that. If it fails, e.g. as there is no device, a start that a "
				"failed audio.setDevice left pending stays: the next audio.setDevice still starts its device.",
				noParameters(), statusSchema(), false},
			[this](CommandContext& context)
			{
				if (m_lost && !m_device)
				{
					m_startAfterFailure = false;
					if (!m_lost->restart)
					{
						m_lost->restart = true;
						context.emit("audio.changed", status());
					}
					return status();
				}
				// One that fails leaves a pending start as it was: the caller asked for the device to run.
				require(m_device != nullptr, "there is no audio device; set one with audio.setDevice");
				require(!m_device->running(), "the audio device is already running");
				startDevice();
				m_startAfterFailure = false;
				if (m_lost)
					m_lost->restart = true; // a fallback runs
				Json result = status();
				context.emit("audio.changed", result);
				return result;
			});
		engine.registerCommand(
			{"audio.stop", 1,
				"Stops the audio device. Does nothing if it isn't running. What the transport did on its own until "
				"then, "
				"such as a punch in, is taken over and announced with transport.changed (see transport.update). While "
				"the device is lost (see audio.reset), it stays stopped once it returns (restart in lost), and "
				"audio.changed announces that.",
				noParameters(), statusSchema(), false},
			[this](CommandContext& context)
			{
				m_startAfterFailure = false;
				if (m_device && m_device->running())
				{
					stopDevice();
					// What the audio thread changed since the cue thread last looked: it ends without a last look.
					if (syncTransport(&context))
						context.emit("transport.changed", transportStatus());
					if (m_lost)
						m_lost->restart = false;
					context.emit("audio.changed", status());
				}
				else if (m_lost && m_lost->restart)
				{
					m_lost->restart = false;
					context.emit("audio.changed", status());
				}
				return status();
			});
		engine.registerCommand(
			{"audio.capture", 1,
				"Captured output samples of one output channel of the dummy device, from frame start, at most "
				"1048576 frames.",
				Json::parse(R"({"type": "object", "additionalProperties": false,
					"required": ["channel", "start", "frames"], "properties": {"channel": {"type": "integer"},
					"start": {"type": "integer"}, "frames": {"type": "integer"}}})"),
				Json::parse(R"({"type": "object", "properties": {"samples": {"type": "array"}},
					"required": ["samples"]})"),
				true},
			[this](CommandContext& context)
			{
				const audio::DummyDevice& device = requireDummy();
				const Json& parameters = context.parameters();
				const auto channel = parameters.at("channel").get<int64_t>();
				const auto start = parameters.at("start").get<int64_t>();
				const auto frames = parameters.at("frames").get<int64_t>();
				require(channel >= 0 && channel < device.format().outputChannels,
					"no output channel " + std::to_string(channel));
				require(start >= 0, "start must not be negative");
				require(frames >= 0 && frames <= g_maxCaptureRead, "frames must be from 0 to 1048576");
				return Json{{"samples",
					device.captured(
						static_cast<int>(channel), static_cast<size_t>(start), static_cast<size_t>(frames))}};
			});
		engine.registerCommand(
			{"audio.captureInput", 1,
				"What an input channel of the audio device recorded at project positions from start, at most 1048576 "
				"frames: its input goes where the transport played the record offset before it arrived (see "
				"audio.get), only while the transport plays, and the last cycle lap over the ones before. Up to the "
				"device's captureSeconds (audio.setDevice) from position 0; positions not recorded are silent. Only "
				"while the device stands.",
				Json::parse(R"({"type": "object", "additionalProperties": false,
					"required": ["channel", "start", "frames"], "properties": {"channel": {"type": "integer"},
					"start": {"type": "integer"}, "frames": {"type": "integer"}}})"),
				Json::parse(R"({"type": "object", "properties": {"samples": {"type": "array"}},
					"required": ["samples"]})"),
				true},
			[this](CommandContext& context)
			{
				require(m_device != nullptr, "there is no audio device; set one with audio.setDevice");
				require(!m_device->running(), "the audio device is running");
				const Json& parameters = context.parameters();
				const auto channel = parameters.at("channel").get<int64_t>();
				const auto start = parameters.at("start").get<int64_t>();
				const auto frames = parameters.at("frames").get<int64_t>();
				require(channel >= 0 && channel < m_device->format().inputChannels,
					"no input channel " + std::to_string(channel));
				require(start >= 0, "start must not be negative");
				require(frames >= 0 && frames <= g_maxCaptureRead, "frames must be from 0 to 1048576");
				const std::vector<float>& samples = m_capturedInput[static_cast<size_t>(channel)];
				const auto begin = static_cast<size_t>(std::min<int64_t>(start, static_cast<int64_t>(samples.size())));
				const size_t end = std::min(samples.size(), begin + static_cast<size_t>(frames));
				return Json{{"samples",
					std::vector<float>(samples.begin() + static_cast<std::ptrdiff_t>(begin),
						samples.begin() + static_cast<std::ptrdiff_t>(end))}};
			});
		registerAnalysisCommands(engine);
		registerMixdownCommands(engine);
		registerVideoExportCommands(engine);
		registerAdmCommands(engine);
		registerMeterCommands(engine);
		registerTransportCommands(engine);
		registerArrangerCommands(engine);
		m_midi.registerCommands(engine);
		m_controlRoom.registerCommands(engine);
		m_headTracking.registerCommands(engine);
		m_sync.registerCommands(engine, m_midi);
		m_link.registerCommands(engine, [this] { return m_transport.playing(); });
		registerMidiTapCommands(engine);
		registerAuditionCommands(engine);
		registerExternalEffectCommands(engine);
		registerExternalInstrumentCommands(engine);
	}

	void AudioEngine::sent(bool accepted)
	{
		if (accepted)
		{
			if (!m_device || !m_device->running())
				m_transport.update(); // no audio thread applies the request
			m_transport.sync();
		}
		{
			const std::scoped_lock lock(m_cueMutex);
			m_cueState.playing = m_transport.playing();
			m_cueState.settings = m_transport.settings();
			m_cueState.locate = -1; // sent or not, the cursor shows where playback goes (cueLocate)
			if (!accepted)
				m_cueState.start = -1; // the start cueStart announced doesn't come
		}
		require(accepted, "the transport is busy; try again");
	}

	bool AudioEngine::syncTransport(CommandContext* context)
	{
		const ArrangerState arranger = m_transport.arranger(); // a new step or repeat is announced too
		const bool moved = !samePlace(arranger, m_announcedArranger);
		m_announcedArranger = arranger;
		const bool changed = m_transport.sync();
		if (m_recordWhenLocked && m_transport.playing() && !m_transport.recordingNow())
		{
			// The timecode locked and playback started: the record the machine was asked for starts now (p. 1513).
			m_recordWhenLocked = false;
			sent(m_transport.record(true));
		}
		if (!changed)
			return moved;
		{
			const std::scoped_lock lock(m_cueMutex);
			m_cueState.playing = m_transport.playing();
		}
		// Play Selection Solo restored when playback stopped on its own or when the device stopped.
		if (!m_transport.playing() && m_selectionSoloRestore && context != nullptr)
			m_selectionSoloRestore(*context);
		if (m_device && m_directMonitoring) // as after a transport command
			routeDirectly(m_snapshots.latest(), devicePorts(m_snapshots.latest().busses, m_inputPorts, m_outputPorts));
		return true;
	}

	HostTime AudioEngine::play(time::Samples from, time::Samples stopAt)
	{
		const ArrangerPlan& plan = *m_snapshots.latest().arranger;
		const bool arranged = plan.plays() && !m_linear;
		// While playing, Play ends a Repeat Forever loop (reference manual p. 407): playback goes on with the next
		// step, or past the chain if the looping step is the last one.
		if (from < 0 && !m_transport.playing() && m_transport.settings().startMode == StartMode::Selection &&
			m_selectionStart < 0)
			throw CommandError("startMode selection needs a selection");
		if (arranged && m_transport.playing())
		{
			const ArrangerState state = m_transport.arranger();
			const auto step = static_cast<size_t>(state.step);
			if (state.step >= 0 && step < plan.steps.size() && plan.steps[step].mode == ArrangerRepeat::Forever)
			{
				if (step + 1 < plan.steps.size())
				{
					ArrangerState next;
					next.step = state.step + 1;
					arrange(next); // at the next jump point, or at once with the jump mode none
				}
				else
				{
					sent(m_transport.arrange(ArrangerState(), false)); // past the chain: on linearly from here
				}
				return 0;
			}
		}
		// In arranger mode playback outside the chain's events starts at the chain's start: where play starts (the
		// cursor, the left locator, the selection start per startMode), and a triggered event that loops there counts
		// as inside too, so Play keeps it instead of the chain's first step (#880).
		time::Samples chainFrom = -1; // with a start outside the chain: the chain's first step's start
		if (arranged && !m_transport.playing())
		{
			const time::Samples at = m_transport.playStart(from);
			const ArrangerState state = m_transport.arranger();
			const auto section = static_cast<size_t>(state.section);
			const bool inLoop = state.step < 0 && state.section >= 0 && section < plan.sections.size() &&
				plan.sections[section].start <= at && at < plan.sections[section].end;
			const bool inStep = std::any_of(plan.steps.begin(), plan.steps.end(),
				[&](const ArrangerPlanStep& step)
				{
					const ArrangerSection& stepSection = plan.sections.at(static_cast<size_t>(step.section));
					return stepSection.start <= at && at < stepSection.end;
				});
			if (!inLoop && !inStep)
			{
				chainFrom = plan.sections.at(static_cast<size_t>(plan.steps.at(0).section)).start;
				ArrangerState first;
				first.step = 0;
				arrange(first);
			}
		}
		if (chainFrom >= 0)
			from = chainFrom;
		if (m_device && !m_transport.playing())
		{
			const time::Samples on = playsOn(); // until the audio thread applies a stop sent just now
			cueStart(m_transport.startPosition(from), m_transport.playStart(from));
			cue(m_transport.startPosition(from), false, m_device->format().blockSize, true, m_transport.playStart(from),
				on);
			// Only starting playback waits for the samplers' samples, not locating or a count-in (#1180).
			waitForSamples(g_startWait);
			resetExportMaximaOnStart();
		}
		const HostTime at = m_transport.playing() ? 0 : linkStart(m_transport.startPosition(from));
		sent(m_transport.play(from, stopAt, at));
		return at;
	}

	void AudioEngine::startPlayback(time::Samples from, time::Samples stopAt)
	{
		const bool starts = !m_transport.playing();
		if (starts && m_sync.mmcMaster())
		{
			// MMC master (reference manual p. 1513): the machine gets a locate to where playback starts and play.
			// While following timecode, playback then starts where the timecode locks, not on the internal clock; with
			// the source internal it starts here as well.
			const RenderSnapshot& snapshot = m_snapshots.latest();
			if (!m_sync.mmcLocate(
					m_transport.startPosition(from), snapshot.sampleRate, snapshot.frameRate, snapshot.startTime) ||
				!m_sync.mmcPlay())
				refuseMmcSend("play");
			if (m_sync.mmcPlayWaits())
				return;
		}
		const HostTime at = play(from, stopAt);
		if (starts)
			m_link.started(at);
	}

	HostTime AudioEngine::linkStart(time::Samples position, HostTime counted) const
	{
		if (!m_device || !m_device->running())
			return 0;
		// The audio thread takes the start with its next block, which may be nearly due: a few blocks from now it can
		// still start on time.
		const audio::DeviceFormat& format = m_device->format();
		const auto nanoseconds = [&format](double frames) { return std::llround(frames * 1e9 / format.sampleRate); };
		constexpr HostTime margin = 10000000; // 10 ms
		return m_link.startAt(position,
			hostTime() + margin + counted +
				nanoseconds((3.0 * format.blockSize) + m_outputLatency.load(std::memory_order_relaxed)));
	}

	HostTime AudioEngine::sendRecord(const graph::CountIn& countIn, time::Samples from)
	{
		const HostTime counted =
			m_device ? std::llround(static_cast<double>(countIn.length) * 1e9 / m_device->format().sampleRate) : 0;
		const HostTime at = linkStart(m_transport.startPosition(from), counted);
		sent(m_transport.record(true, countIn, from, at != 0 ? at - counted : 0));
		return at == 0 && counted > 0 ? hostTime() + counted : at;
	}

	void AudioEngine::stop()
	{
		const bool played = m_transport.playing();
		m_recordWhenLocked = false; // a record that waited for the timecode is off
		if (m_sync.mmcMaster())
			m_sync.mmcStop(); // the machine control destination gets the stop (reference manual p. 1513)
		sent(m_transport.stop());
		m_link.stopped(played);
	}

	graph::CountIn AudioEngine::countInFrom(time::Samples start, time::Samples recordStart) const
	{
		const RenderSnapshot& snapshot = m_snapshots.latest();
		const metronome::MetronomeSettings& settings = snapshot.metronome;
		graph::CountIn countIn;
		if (!settings.countIn)
			return countIn;
		const double rate = snapshot.sampleRate;
		const time::Ticks tick = snapshot.tempo.toTicks(start, rate);
		const time::Ticks at =
			snapshot.tempo.toTicks(recordStart, rate); // the signature and tempo where recording starts
		if (settings.countInSignature == metronome::CountInSignature::Project)
		{
			// From the start of the bar countInBars before the one playback starts in. A start that rounds to just
			// before a bar line is in the bar that starts there.
			int64_t bar = snapshot.signatures.toBarsBeats(tick).bar;
			if (snapshot.tempo.toSamples(snapshot.signatures.barStart(bar + 1), rate) <= start)
				++bar;
			countIn.projectTime = true;
			countIn.origin = snapshot.tempo.toSamples(snapshot.signatures.barStart(bar - settings.countInBars), rate);
			countIn.length = start - countIn.origin;
			return countIn;
		}
		const time::TimeSignature signature = settings.countInSignature == metronome::CountInSignature::Custom
			? settings.customSignature
			: snapshot.signatures.signatureAt(at);
		countIn.bpm = snapshot.tempo.bpmAt(at);
		countIn.numerator = signature.numerator;
		countIn.denominator = signature.denominator;
		countIn.eventPattern = settings.countInSignature == metronome::CountInSignature::Start;
		countIn.patternTick = at;
		const metronome::ConstantTimeline timeline{countIn.bpm, signature, rate};
		countIn.length = timeline.toSamples(timeline.barStart(settings.countInBars));
		return countIn;
	}

	graph::CountIn AudioEngine::cueCountIn(time::Samples from)
	{
		const time::Samples first = m_transport.startPosition(from);
		if (m_device)
		{
			const time::Samples on = playsOn(); // until the audio thread applies a stop sent just now
			cueStart(first, -1);
			cue(first, false, m_device->format().blockSize, true, -1, on);
		}
		return countInAt(first, from);
	}

	graph::CountIn AudioEngine::countInAt(time::Samples first, time::Samples from) const
	{
		const TransportSettings& settings = m_transport.settings();
		return countInFrom(first, Transport::recordStart(settings, m_transport.playStart(from), first));
	}

	time::Samples AudioEngine::recordFrom() const
	{
		const TransportSettings& settings = m_transport.settings();
		switch (settings.recordStart)
		{
		case RecordStart::LeftLocator:
			return settings.punchIn ? settings.punchInPoint() : settings.left;
		case RecordStart::Selection:
			if (m_selectionStart < 0)
				throw CommandError("recordStart selection needs a selection");
			return m_selectionStart;
		case RecordStart::Cursor:
			break;
		}
		if (settings.startMode == StartMode::Selection && m_selectionStart < 0)
			throw CommandError("startMode selection needs a selection");
		return -1;
	}

	void AudioEngine::restartCountIn()
	{
		// Not cued here as from stop: the cue thread follows the count-in's new start (countInStart). A count-in that
		// ended on the audio thread before the command thread saw it plays on, and the audio thread ignores this
		// request (Transport::apply); a cue as from stop would take the voices of the streams that play (#747).
		m_link.startMoved(sendRecord(countInAt(m_transport.startPosition())));
	}

	void AudioEngine::refuseMmcSend(const std::string& command) const
	{
		throw CommandError("the machine control output " +
			(m_sync.mmcOutput().empty() ? std::string("(none named in machineControl.output)") : m_sync.mmcOutput()) +
			" is not connected: MMC master cannot send " + command);
	}

	void AudioEngine::syncSettingsChanged()
	{
		if (!m_sync.mmcPlayWaits())
			m_recordWhenLocked = false; // MMC master no longer waits for the timecode: no record starts on a lock
	}

	void AudioEngine::record(bool on)
	{
		if (on && m_transport.countingIn())
			return; // already on its way
		if (on && m_describeRecording)
			if (const std::vector<std::string> locked = m_describeRecording().locked; !locked.empty())
				throw CommandError(
					locked.front() + " is locked: unlock it, or turn its record enable off, to start recording");
		// Before anything is stopped or discarded: a record MMC master can't tell the machine about is refused, as
		// a play is, whatever the timecode source is.
		if (on && m_sync.mmcMaster() && !m_sync.mmcOutputConnected())
			refuseMmcSend("record");
		time::Samples from = -1;
		if (on && !m_transport.playing())
		{
			from = recordFrom();
		}
		else if (on && m_transport.recording() && m_transport.settings().recordMode == RecordMode::ReRecord)
		{
			// From the exact same position, with the pre-roll and the count-in (reference manual p. 339). One from the
			// cursor that the audio thread hasn't started yet starts where a new one does.
			from = m_transport.recordedFrom();
			if (from < 0)
				from = recordFrom();
			sent(m_transport.stop(true));
		}
		graph::CountIn countIn;
		if (on && !m_transport.playing())
		{
			countIn = cueCountIn(from);
			// Playback that starts at once waits for the samplers' samples, as with play; a count-in doesn't (#1200).
			if (m_device && countIn.length == 0)
				waitForSamples(g_startWait);
			resetExportMaximaOnStart();
		}
		const bool played = m_transport.playing();
		if (on && !played)
		{
			const RenderSnapshot& snapshot = m_snapshots.latest();
			const time::Samples at = m_transport.startPosition(from); // where playback and recording start
			if (m_sync.mmcPlayWaits())
			{
				// As a play that waits for the timecode: the machine gets locate, play and the record command, and
				// recording starts where the timecode locks (p. 1513).
				m_recordWhenLocked = true;
				if (!m_sync.mmcLocate(at, snapshot.sampleRate, snapshot.frameRate, snapshot.startTime) ||
					!m_sync.mmcPlay() || !m_sync.mmcRecord(true))
				{
					m_recordWhenLocked = false;
					refuseMmcSend("record");
				}
				return;
			}
			if (m_sync.mmcMaster())
			{
				// The machine gets locate and play as well, so that it starts and sends timecode back; a record it
				// can't be told is refused, as a play is.
				if (!m_sync.mmcLocate(at, snapshot.sampleRate, snapshot.frameRate, snapshot.startTime) ||
					!m_sync.mmcPlay() || !m_sync.mmcRecord(true))
					refuseMmcSend("record");
			}
			else
			{
				m_sync.mmcRecord(true); // nothing without MMC master
			}
			m_link.started(sendRecord(countIn, from)); // the peers play on through a Re-Record
			return;
		}
		if (!on)
			m_recordWhenLocked = false;
		m_sync.mmcRecord(on);
		sent(m_transport.record(on));
		if (played && !m_transport.playing()) // off during a count-in
			m_link.stopped(true);
	}

	void AudioEngine::setTransportSettings(const TransportSettings& settings)
	{
		const time::Samples before = m_transport.startPosition();
		sent(m_transport.set(settings));
		if (m_transport.countingIn() && m_transport.startPosition() != before)
			restartCountIn();
	}

	void AudioEngine::prepareRecorder()
	{
		m_played =
			PlayedPositions(static_cast<size_t>(g_maxRecordOffset + g_maxInputLatency) + m_device->format().blockSize);
		m_recorder.prepare(m_device->format().inputChannels, m_device->format().blockSize);
	}

	bool AudioEngine::finishRecording()
	{
		const auto deadline = std::chrono::steady_clock::now() + g_finishWait;
		while (m_device && m_device->running() && m_recorder.busy())
		{
			if (std::chrono::steady_clock::now() >= deadline)
				return false;
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		if (m_device && m_recorder.busy())
			prepareRecorder(); // it stands, so no more input comes: the recording ends with what did
		return true;
	}

	Json AudioEngine::recordingState() const
	{
		Json state = m_recorder.state();
		if (!m_transport.recordingNow())
			return state;
		// The recorder hears of a MIDI take only when input comes: it goes on to where the transport plays now, and
		// so do the notes still held in it.
		const time::Samples now = m_transport.position();
		const auto extend = [now](Json& item)
		{
			item["length"] =
				std::max(item.at("length").get<time::Samples>(), now - item.at("position").get<time::Samples>());
		};
		for (Json& track : state.at("tracks"))
			if (track.value("recording", false) && !track.at("takes").empty())
			{
				extend(track.at("takes").back());
				for (Json& note : track.at("notes"))
					if (note.value("held", false))
						extend(note);
			}
		return state;
	}

	Json AudioEngine::transportStatus() const
	{
		const TransportSettings& settings = m_transport.settings();
		return {{"playing", m_transport.playing()}, {"recording", m_transport.recording()},
			{"countingIn", m_transport.countingIn()}, {"position", m_transport.position()},
			{"start", m_transport.playbackStart()}, {"left", settings.left}, {"right", settings.right},
			{"cycle", settings.cycle}, {"startMode", startModeName(settings.startMode)},
			{"returnToStart", settings.returnToStart}, {"punchIn", settings.punchIn}, {"punchOut", settings.punchOut},
			{"lockPunchToLocators", settings.lockPunchToLocators}, {"punchInPosition", settings.punchInPoint()},
			{"punchOutPosition", settings.punchOutPoint()}, {"preRoll", settings.preRoll},
			{"preRollAmount", settings.preRollAmount}, {"postRoll", settings.postRoll},
			{"postRollAmount", settings.postRollAmount}, {"metronome", settings.metronome},
			{"videoFollowsEditing", settings.videoFollowsEditing},
			{"audioRecordMode", g_audioRecordModes.at(static_cast<size_t>(settings.audioRecordMode))},
			{"midiRecordMode", g_midiRecordModes.at(static_cast<size_t>(settings.midiRecordMode))},
			{"midiCycleRecordMode", g_midiCycleRecordModes.at(static_cast<size_t>(settings.midiCycleRecordMode))},
			{"recordMode", g_recordModes.at(static_cast<size_t>(settings.recordMode))},
			{"recordStart", g_recordStarts.at(static_cast<size_t>(settings.recordStart))},
			{"lockRecord", settings.lockRecord}, {"recordWaiting", m_transport.recordWaits() || m_recordWhenLocked},
			{"laps", m_transport.laps()}, // after the position: at least as new (a braced list runs in order)
			{"locates", m_transport.locates()},
			{"arrangerJumps", m_transport.arrangerJumps()}, // the arranger turns while playing, counted on the same way
			{"arrangerJumpFrom", m_transport.arrangerJumpFrom()}, // where the last turn jumped from, -1 before one
			{"arranger", arrangerStatus()}};
	}

	Json AudioEngine::arrangerStatus() const
	{
		const ArrangerPlan& plan = *m_snapshots.latest().arranger;
		const ArrangerState state = m_transport.arranger();
		// While the plan doesn't play (arranger mode off, or an empty chain) nothing is in the chain: report no step,
		// so the editor doesn't mark a stale row as the one playing.
		if (!plan.plays())
			return {{"step", -1}, {"repeat", 0}, {"event", uint64_t{0}}};
		const auto step = static_cast<size_t>(state.step);
		const int32_t section = state.step >= 0 && step < plan.steps.size() ? plan.steps[step].section : state.section;
		const auto event = section >= 0 && static_cast<size_t>(section) < plan.sections.size()
			? plan.sections[static_cast<size_t>(section)].event
			: uint64_t{0};
		return {{"step", state.step}, {"repeat", state.repeat}, {"event", event}};
	}

	bool AudioEngine::arrange(const ArrangerState& state)
	{
		// The plan travels with the request on this thread, so the state arrives with the events its indices mean
		// and the generation it walks: a later plan change finds the state again, and the cue thread knows which plan
		// the published state means (#885).
		const std::shared_ptr<const ArrangerPlan> plan = m_snapshots.latest().arranger;
		const int32_t section =
			state.step >= 0 ? plan->steps.at(static_cast<size_t>(state.step)).section : state.section;
		if (m_transport.playing() && plan->jump != ArrangerJump::None)
		{
			sent(m_transport.arrange(state, true, plan.get()));
			return false; // queued for the next jump point: the audio thread counts the jump when it comes
		}
		locate({{"position", plan->sections.at(static_cast<size_t>(section)).start}});
		sent(m_transport.arrange(state, false, plan.get()));
		return true; // applied at once
	}

	void AudioEngine::registerArrangerCommands(Engine& engine)
	{
		const auto command = [this, &engine](const char* name, const char* description, const char* parameters,
								 std::function<bool(const Json&)> handle)
		{
			engine.registerCommand({name, 1, description, Json::parse(parameters), transportSchema(), false},
				[this, command = std::string(name), handle = std::move(handle)](CommandContext& context)
				{
					const Json before = m_transportHook ? transportStatus() : Json();
					const bool atOnce = handle(context.parameters());
					m_announcedArranger = m_transport.arranger();
					Json result = transportStatus();
					context.emit("transport.changed", result);
					// An arranger jump that applied at once while playing punches running write passes out, as a
					// locate does (p. 894); one queued for a jump point is counted when the audio thread turns.
					if (m_transportHook && atOnce)
						m_transportHook(context, command, before, result);
					return result;
				});
		};
		command("arranger.goToStep",
			"Arranger mode: plays the active chain from a step (0 for the first) and repeat (default 0): at once while "
			"stopped (the cursor goes to the step's event) or with the jump mode none, otherwise at the next jump "
			"point of the event playing (arranger.setMode jumpMode). Previous and Next Chain Step, First and Last "
			"Repeat, and a click in the chain list do this. While playing, the jump is a transport jump for automation "
			"write passes: they punch out where playback was, unless Continue Writing on Transport Jump is on "
			"(reference manual p. 894). Returns the transport's state.",
			R"({"type": "object", "additionalProperties": false, "required": ["step"],
				"properties": {"step": {"type": "integer"}, "repeat": {"type": "integer"}}})",
			[this](const Json& parameters)
			{
				const ArrangerPlan& plan = *m_snapshots.latest().arranger;
				require(plan.plays(), "arranger mode is off or the active chain is empty");
				ArrangerState state;
				state.step = parameters.at("step").get<int32_t>();
				state.repeat = parameters.value("repeat", 0);
				require(state.step >= 0 && static_cast<size_t>(state.step) < plan.steps.size(),
					"the active chain has no step " + std::to_string(state.step));
				const ArrangerPlanStep& step = plan.steps.at(static_cast<size_t>(state.step));
				require(state.repeat >= 0 && (step.mode == ArrangerRepeat::Forever || state.repeat < step.repeats),
					"step " + std::to_string(state.step) + " has " + std::to_string(step.repeats) + " repeats");
				return arrange(state);
			});
		command("arranger.trigger",
			"Arranger mode, Jump Mode: plays an arranger event (event, its id, or number, 1 for the first in timeline "
			"order, as the key commands Trigger Arranger Event 1 to 9 name them) in a loop until another one is "
			"triggered or a step is chosen with arranger.goToStep: at once while stopped or with the jump mode none, "
			"otherwise at the next jump point of the event playing. While playing, the jump is a transport jump for "
			"automation write passes, as arranger.goToStep's is (reference manual p. 894). Returns the transport's "
			"state.",
			R"({"type": "object", "additionalProperties": false, "minProperties": 1,
				"properties": {"event": {"type": "integer"}, "number": {"type": "integer"}}})",
			[this](const Json& parameters)
			{
				const ArrangerPlan& plan = *m_snapshots.latest().arranger;
				require(plan.plays(), "arranger mode is off or the active chain is empty");
				require(parameters.size() == 1, "give event or number");
				ArrangerState state;
				if (parameters.contains("number"))
				{
					// The sections are in the project's order: the number counts them in timeline order.
					std::vector<int32_t> order(plan.sections.size());
					std::iota(order.begin(), order.end(), 0);
					std::stable_sort(order.begin(), order.end(),
						[&plan](int32_t a, int32_t b)
						{
							return plan.sections[static_cast<size_t>(a)].start <
								plan.sections[static_cast<size_t>(b)].start;
						});
					const auto number = parameters.at("number").get<int64_t>();
					require(number >= 1 && static_cast<size_t>(number) <= order.size(),
						"there is no arranger event " + std::to_string(number));
					state.section = order[static_cast<size_t>(number - 1)];
				}
				else
				{
					const auto id = parameters.at("event").get<uint64_t>();
					const auto found = std::find_if(plan.sections.begin(), plan.sections.end(),
						[id](const ArrangerSection& section) { return section.event == id; });
					require(found != plan.sections.end(), "no arranger event " + std::to_string(id));
					state.section = static_cast<int32_t>(found - plan.sections.begin());
				}
				return arrange(state);
			});
	}

	void AudioEngine::portSettingsChanged(CommandContext& context, bool audioPorts, bool midiPorts, bool midiBackends)
	{
		if (audioPorts)
			context.emit("audio.portsChanged", ports());
		if (midiBackends)
			m_midi.backendsChanged(context);
		else if (midiPorts)
			m_midi.applySettings(context);
	}

	void AudioEngine::setStopAfterPunchOut(bool stop)
	{
		if (m_transport.settings().stopAfterPunchOut == stop)
			return;
		TransportSettings settings = m_transport.settings();
		settings.stopAfterPunchOut = stop;
		sent(m_transport.set(settings));
	}

	void AudioEngine::applyTransportModes()
	{
		const TransportSettings& current = m_transport.settings();
		TransportSettings settings = current;
		const auto mode = [this](const char* key, const auto& names, auto& value)
		{
			const auto name = std::find(names.begin(), names.end(), m_settings.value(key).template get<std::string>());
			if (name != names.end())
				value = static_cast<std::decay_t<decltype(value)>>(name - names.begin());
		};
		mode("transport.startMode", g_startModes, settings.startMode);
		mode("transport.audioRecordMode", g_audioRecordModes, settings.audioRecordMode);
		mode("transport.midiRecordMode", g_midiRecordModes, settings.midiRecordMode);
		mode("transport.midiCycleRecordMode", g_midiCycleRecordModes, settings.midiCycleRecordMode);
		settings.returnToStart = m_settings.get(settings::g_transportReturnToStart);
		settings.videoFollowsEditing = m_settings.get(settings::g_transportVideoFollowsEditing);
		if (settings.startMode == current.startMode && settings.audioRecordMode == current.audioRecordMode &&
			settings.midiRecordMode == current.midiRecordMode &&
			settings.midiCycleRecordMode == current.midiCycleRecordMode &&
			settings.returnToStart == current.returnToStart &&
			settings.videoFollowsEditing == current.videoFollowsEditing)
			return;
		sent(m_transport.set(settings));
		m_transportMoved = true;
	}

	void AudioEngine::rememberTransportModes(CommandContext& context)
	{
		const TransportSettings& settings = m_transport.settings();
		Json modes = {{"transport.startMode", startModeName(settings.startMode)},
			{"transport.returnToStart", settings.returnToStart},
			{"transport.videoFollowsEditing", settings.videoFollowsEditing},
			{"transport.audioRecordMode", g_audioRecordModes.at(static_cast<size_t>(settings.audioRecordMode))},
			{"transport.midiRecordMode", g_midiRecordModes.at(static_cast<size_t>(settings.midiRecordMode))},
			{"transport.midiCycleRecordMode",
				g_midiCycleRecordModes.at(static_cast<size_t>(settings.midiCycleRecordMode))}};
		for (auto mode = modes.begin(); mode != modes.end();)
			mode = m_settings.value(mode.key()) == mode.value() ? modes.erase(mode) : std::next(mode);
		if (modes.empty())
			return;
		try
		{
			m_engine->setSettings(context, modes);
		}
		catch (const settings::SettingsError& error)
		{
			// The transport has the modes all the same; they don't outlive the run.
			logging::warning("The transport's modes can't be kept: {}", error.what());
		}
	}

	void AudioEngine::setChase(const MidiChase& chase)
	{
		m_chase = chase;
		for (const auto& [id, sequencer] : m_sequencers)
			sequencer->setChase(chase);
	}

	AudioEngine::PreviewRange AudioEngine::previewRange(double seconds, std::optional<time::Samples> start) const
	{
		require(m_device != nullptr && m_programs, "there is no audio device; set one with audio.setDevice");
		require(!m_transport.recording() && !m_transport.countingIn(), "stop recording first");
		const RenderSnapshot& snapshot = m_snapshots.latest();
		const auto bus = std::find_if(snapshot.busses.begin(), snapshot.busses.end(),
			[](const RenderBus& candidate) { return candidate.mainMix && playsTestSignal(candidate); });
		require(
			bus != snapshot.busses.end(), "the preview is a stereo mixdown: set a stereo output bus as the main mix");
		require(projectEnd() > 0, "the project has no audio to preview");
		require(m_device->format().sampleRate == snapshot.sampleRate,
			"the device runs at " + std::to_string(std::lround(m_device->format().sampleRate)) +
				" Hz, not at the project's sample rate of " + std::to_string(std::lround(snapshot.sampleRate)) +
				" Hz; set the device to the project's sample rate");
		PreviewRange range;
		range.bus = bus->id;
		range.length = static_cast<time::Samples>(std::llround(std::max(0.0, seconds) * snapshot.sampleRate));
		const time::Samples end = projectEnd();
		if (start)
			range.from = std::clamp(*start, time::Samples{0}, end);
		else if (end > range.length)
			range.from = (end - range.length) / 2;
		return range;
	}

	PreviewAudio AudioEngine::renderPreview(double seconds, std::optional<time::Samples> start)
	{
		const PreviewRange range = previewRange(seconds, start);
		const audio::DeviceFormat& format = m_device->format();
		PreviewAudio preview;
		preview.sampleRate = m_snapshots.latest().sampleRate;
		preview.channels = 2;
		const auto total = static_cast<uint64_t>(range.length);
		preview.samples.resize(static_cast<size_t>(total) * static_cast<size_t>(preview.channels));

		const bool running = m_device->running();
		if (running)
			stopDevice();
		const TransportSettings settings = m_transport.settings();
		const time::Samples cursor = m_transport.position();
		const bool playing = m_transport.playing();
		TransportSettings plain = settings;
		plain.cycle = plain.preRoll = plain.postRoll = plain.punchIn = plain.punchOut = false;
		plain.returnToStart = plain.metronome = false;
		plain.startMode = StartMode::Cursor;
		const auto offline = [this](bool on)
		{
			if (m_slots)
				m_slots->setProcessMode(on ? plugin::ProcessMode::Offline : plugin::ProcessMode::Realtime);
		};
		const auto restore = [&]
		{
			m_linear = false;
			offline(false);
			sent(m_transport.stop());
			sent(m_transport.set(settings));
			cue(cursor, false, format.blockSize, true);
			sent(m_transport.locate(cursor));
			if (playing)
				play();
			if (running)
				startDevice();
		};
		uint64_t renderedFrames = 0;
		try
		{
			offline(true);
			sent(m_transport.set(plain));
			if (playing)
				sent(m_transport.stop());
			m_linear = true;
			cue(range.from, false, format.blockSize, true);
			sent(m_transport.locate(range.from));
			play();
			const graph::CompiledGraph& graph = m_programs->latest().graph;
			const int node = graph.find(range.bus);
			require(node >= 0 && graph.outputChannels(node) >= 2, "the main mix has no stereo output");
			const uint32_t latency = graph.pathLatency(node);
			uint32_t skip = latency;
			uint64_t remaining = total;
			render(total + latency,
				[&](uint32_t frames)
				{
					uint32_t begin = 0;
					if (skip > 0)
					{
						begin = std::min(skip, frames);
						skip -= begin;
					}
					if (begin >= frames)
						return;
					const auto count = static_cast<uint32_t>(std::min<uint64_t>(frames - begin, remaining));
					if (count == 0)
						return;
					remaining -= count;
					const float* left = graph.audio(node)[0] + begin;
					const float* right = graph.audio(node)[1] + begin;
					for (uint32_t i = 0; i < count; ++i)
					{
						preview.samples[((renderedFrames + i) * 2) + 0] = left[i];
						preview.samples[((renderedFrames + i) * 2) + 1] = right[i];
					}
					renderedFrames += count;
				});
		}
		catch (...)
		{
			restore();
			throw;
		}
		restore();
		return preview;
	}

	void AudioEngine::playPreview(std::vector<float> samples, int channels, double sampleRate, std::string file)
	{
		require(m_device != nullptr, "there is no audio device; set one with audio.setDevice");
		m_preview.play(std::move(samples), channels, sampleRate, std::move(file));
	}

	void AudioEngine::stopPreview()
	{
		m_preview.stop();
	}

	time::Samples AudioEngine::projectEnd() const
	{
		const RenderSnapshot& snapshot = m_snapshots.latest();
		time::Samples end = 0;
		for (const RenderChannel& channel : snapshot.channels)
		{
			for (const RenderAudioEvent& event : channel.audioEvents)
			{
				if (event.repeated)
					continue;
				// The event's length is in media frames; the project may run at another rate. In doubles, so that an
				// event however late or long can't overflow (#596).
				double ratio = 1.0;
				if (event.media >= 0 && static_cast<size_t>(event.media) < snapshot.media.size())
					ratio = snapshot.sampleRate / snapshot.media[static_cast<size_t>(event.media)].sampleRate;
				const double eventEnd = static_cast<double>(event.start) + (static_cast<double>(event.length) * ratio);
				end = std::max(end,
					static_cast<time::Samples>(std::llround(std::min(eventEnd, static_cast<double>(g_maxPosition)))));
			}
			for (const RenderChannel* plays : {&channel, channel.layerFeed.get()})
			{
				if (plays == nullptr)
					continue;
				for (const RenderNote& note : plays->notes)
					if (!note.repeated)
						end = std::max(end, note.end);
				for (const RenderController& controller : plays->controllers)
					if (!controller.repeated)
						end = std::max(end, controller.position);
			}
		}
		// Where the transport would clamp it to, so that a locate cues the voices where the cursor goes (#596).
		return std::min(end, g_maxPosition);
	}

	void AudioEngine::locate(const Json& parameters)
	{
		time::Samples position = 0;
		if (const auto value = parameters.find("position"); value != parameters.end())
		{
			position = value->get<time::Samples>();
			require(position >= 0 && position <= g_maxPosition,
				"position must be 0 to " + std::to_string(g_maxPosition) + " samples");
		}
		else if (const auto by = parameters.find("by"); by != parameters.end())
		{
			const double seconds = by->get<double>();
			require(std::isfinite(seconds), "by must be a number of seconds");
			const double rate = m_snapshots.latest().sampleRate;
			// In doubles first: seconds times the rate may be past what an integer holds.
			const double target = static_cast<double>(m_transport.position()) + (seconds * rate);
			position =
				static_cast<time::Samples>(std::llround(std::clamp(target, 0.0, static_cast<double>(g_maxPosition))));
		}
		else if (const auto target = parameters.find("target"); target != parameters.end())
		{
			const auto name = target->get<std::string>();
			if (name == "projectStart")
			{
				position = 0;
			}
			else if (name == "projectEnd")
			{
				position = projectEnd();
			}
			else if (name == "leftLocator")
			{
				position = m_transport.settings().left;
			}
			else if (name == "rightLocator")
			{
				position = m_transport.settings().right;
			}
			else if (name == "selectionStart" || name == "selectionEnd")
			{
				require(m_selectionStart >= 0 && m_selectionEnd >= 0, "there is no selection");
				position = name == "selectionStart" ? m_selectionStart : m_selectionEnd;
			}
			else
			{
				throw CommandError("no target " + name +
					"; use projectStart, projectEnd, leftLocator, rightLocator, selectionStart or selectionEnd");
			}
		}
		else
		{
			throw CommandError("give a position, by or target");
		}
		// Exactly there, like a start; while playing, playback plays on from the cursor until the audio thread
		// takes the locate. The cue thread cues the same way until it is sent.
		if (m_device)
		{
			cueLocate(position);
			try
			{
				cue(position, false, m_device->format().blockSize, true, -1, playsOn());
				std::function<void()> hook;
				{
					const std::scoped_lock lock(m_locateCuedHookMutex);
					hook = m_locateCuedHook;
				}
				if (hook)
					hook();
			}
			catch (...)
			{
				cueLocate(-1);
				throw;
			}
		}
		// A start that Link's peers still hold back waits for the new position's place in the bar.
		const HostTime at = m_transport.playing() && !m_transport.countingIn() ? linkStart(position) : 0;
		sent(m_transport.locate(position, at));
		if (m_sync.mmcMaster())
		{
			const RenderSnapshot& snapshot = m_snapshots.latest();
			m_sync.mmcLocate(position, snapshot.sampleRate, snapshot.frameRate, snapshot.startTime);
		}
		m_link.startMoved(at);
		if (m_transport.countingIn()) // again, so that it ends on the bar line where playback now starts
			restartCountIn();
	}

	void AudioEngine::setTransport(const Json& parameters)
	{
		TransportSettings settings = m_transport.settings();
		const auto locator = [this, &parameters](const std::string& name, time::Samples& value)
		{
			const auto found = parameters.find(name);
			if (found == parameters.end())
				return;
			if (found->is_string())
			{
				require(found->get<std::string>() == "cursor", name + " must be a position or \"cursor\"");
				value = m_transport.position();
				return;
			}
			value = found->get<time::Samples>();
			require(value >= 0 && value <= g_maxPosition,
				name + " must be 0 to " + std::to_string(g_maxPosition) + " samples");
		};
		locator("left", settings.left);
		locator("right", settings.right);
		locator("punchInPosition", settings.punchInPosition);
		locator("punchOutPosition", settings.punchOutPosition);
		settings.cycle = parameters.value("cycle", settings.cycle);
		settings.returnToStart = parameters.value("returnToStart", settings.returnToStart);
		settings.punchIn = parameters.value("punchIn", settings.punchIn);
		settings.punchOut = parameters.value("punchOut", settings.punchOut);
		settings.lockPunchToLocators = parameters.value("lockPunchToLocators", settings.lockPunchToLocators);
		settings.preRoll = parameters.value("preRoll", settings.preRoll);
		settings.postRoll = parameters.value("postRoll", settings.postRoll);
		for (const auto& [name, value] : {std::pair{"preRollAmount", &settings.preRollAmount},
				 std::pair{"postRollAmount", &settings.postRollAmount}})
			if (const auto found = parameters.find(name); found != parameters.end())
			{
				*value = found->get<time::Samples>();
				require(*value >= 0 && *value <= g_maxRollAmount,
					std::string(name) + " must be 0 to " + std::to_string(g_maxRollAmount) + " samples");
			}
		settings.metronome = parameters.value("metronome", settings.metronome);
		settings.videoFollowsEditing = parameters.value("videoFollowsEditing", settings.videoFollowsEditing);
		settings.lockRecord = parameters.value("lockRecord", settings.lockRecord);
		if (const auto mode = parameters.find("startMode"); mode != parameters.end())
		{
			const auto name = mode->get<std::string>();
			if (name == "cursor")
			{
				settings.startMode = StartMode::Cursor;
			}
			else if (name == "cycleStart")
			{
				settings.startMode = StartMode::CycleStart;
			}
			else if (name == "selection")
			{
				require(m_selectionStart >= 0, "startMode selection needs a selection");
				settings.startMode = StartMode::Selection;
			}
			else if (name == "selectionOrCycleStart")
			{
				settings.startMode = StartMode::SelectionOrCycleStart;
			}
			else
			{
				throw CommandError("startMode must be cursor, cycleStart, selection or selectionOrCycleStart");
			}
		}
		if (const auto mode = parameters.find("audioRecordMode"); mode != parameters.end())
		{
			const auto name = mode->get<std::string>();
			const auto index = static_cast<size_t>(
				std::find(g_audioRecordModes.begin(), g_audioRecordModes.end(), name) - g_audioRecordModes.begin());
			require(index < g_audioRecordModes.size(),
				"audioRecordMode must be keepHistory, cycleHistoryReplace or replace");
			settings.audioRecordMode = static_cast<AudioRecordMode>(index);
		}
		if (const auto mode = parameters.find("midiRecordMode"); mode != parameters.end())
		{
			const auto name = mode->get<std::string>();
			const auto index = static_cast<size_t>(
				std::find(g_midiRecordModes.begin(), g_midiRecordModes.end(), name) - g_midiRecordModes.begin());
			require(index < g_midiRecordModes.size(), "midiRecordMode must be newParts, merge or replace");
			settings.midiRecordMode = static_cast<MidiRecordMode>(index);
		}
		if (const auto mode = parameters.find("midiCycleRecordMode"); mode != parameters.end())
		{
			const auto name = mode->get<std::string>();
			const auto index =
				static_cast<size_t>(std::find(g_midiCycleRecordModes.begin(), g_midiCycleRecordModes.end(), name) -
					g_midiCycleRecordModes.begin());
			require(index < g_midiCycleRecordModes.size(),
				"midiCycleRecordMode must be mix, overwrite, keepLast, stacked or mixStacked");
			settings.midiCycleRecordMode = static_cast<MidiCycleRecordMode>(index);
		}
		if (const auto mode = parameters.find("recordMode"); mode != parameters.end())
		{
			const auto index =
				static_cast<size_t>(std::find(g_recordModes.begin(), g_recordModes.end(), mode->get<std::string>()) -
					g_recordModes.begin());
			require(index < g_recordModes.size(), "recordMode must be punchInOut or reRecord");
			settings.recordMode = static_cast<RecordMode>(index);
		}
		if (const auto start = parameters.find("recordStart"); start != parameters.end())
		{
			const auto index =
				static_cast<size_t>(std::find(g_recordStarts.begin(), g_recordStarts.end(), start->get<std::string>()) -
					g_recordStarts.begin());
			require(index < g_recordStarts.size(), "recordStart must be cursor, leftLocator or selection");
			settings.recordStart = static_cast<RecordStart>(index);
		}
		setTransportSettings(settings);
	}

	Json AudioEngine::setSelection(const Json& parameters)
	{
		const auto startIt = parameters.find("start");
		const auto endIt = parameters.find("end");
		const bool hasStart = startIt != parameters.end() && !startIt->is_null();
		const bool hasEnd = endIt != parameters.end() && !endIt->is_null();
		require(hasStart == hasEnd, "start and end must both be given or null");
		time::Samples start = -1;
		time::Samples end = -1;
		if (hasStart)
		{
			start = startIt->get<time::Samples>();
			end = endIt->get<time::Samples>();
			require(start >= 0 && start <= g_maxPosition,
				"start must be 0 to " + std::to_string(g_maxPosition) + " samples");
			require(end >= start && end <= g_maxPosition,
				"end must be start to " + std::to_string(g_maxPosition) + " samples");
		}
		std::vector<ObjectId> tracks;
		if (const auto found = parameters.find("tracks"); found != parameters.end())
		{
			require(found->is_array(), "tracks must be an array of track ids");
			for (const Json& each : *found)
			{
				require(each.is_number_integer() && each.get<ObjectId>() != 0, "tracks must be track ids");
				tracks.push_back(each.get<ObjectId>());
			}
		}
		if (!hasStart)
			tracks.clear();
		m_selectionStart = start;
		m_selectionEnd = end;
		m_selectionTracks = std::move(tracks);
		m_transport.setSelection(start);
		return {{"start", start >= 0 ? Json(start) : Json(nullptr)}, {"end", end >= 0 ? Json(end) : Json(nullptr)},
			{"tracks", m_selectionTracks}};
	}

	Json AudioEngine::playProjectRange(const std::string& action, CommandContext& context)
	{
		require(m_selectionStart >= 0 && m_selectionEnd >= 0, "there is no selection");
		const time::Samples start = m_selectionStart;
		const time::Samples end = m_selectionEnd;
		// Refused before anything changes: the locators, cycle mode and solo states stay.
		const auto needLength = [start, end] { require(end > start, "the selection has no length"); };
		const auto twoSeconds = static_cast<time::Samples>(std::llround(2.0 * m_snapshots.latest().sampleRate));
		bool loop = false;
		bool solo = false;
		time::Samples from = -1;
		time::Samples stopAt = -1;
		if (action == "fromSelectionStart")
		{
			from = start;
		}
		else if (action == "fromSelectionEnd")
		{
			from = end;
		}
		else if (action == "untilSelectionStart")
		{
			stopAt = start;
			from = std::max<time::Samples>(0, start - twoSeconds);
		}
		else if (action == "untilSelectionEnd")
		{
			stopAt = end;
			from = std::max<time::Samples>(0, end - twoSeconds);
		}
		else if (action == "selection" || action == "selectionSolo")
		{
			needLength();
			from = start;
			stopAt = end;
			solo = action == "selectionSolo";
		}
		else if (action == "loopSelection" || action == "loopSelectionSolo")
		{
			needLength();
			from = start;
			loop = true;
			solo = action == "loopSelectionSolo";
		}
		else
		{
			throw CommandError("unknown action " + action);
		}
		// A solo applies to playback the command starts; while already playing, playback and its solo state stay.
		const bool started = !m_transport.playing();
		bool soloed = false;
		if (solo && started && m_selectionSoloBegin)
		{
			m_selectionSoloBegin(context, m_selectionTracks);
			soloed = true;
		}
		try
		{
			if (loop)
			{
				TransportSettings settings = m_transport.settings();
				settings.left = start;
				settings.right = end;
				settings.cycle = true;
				setTransportSettings(settings);
			}
			startPlayback(from, stopAt);
		}
		catch (...)
		{
			if (soloed && m_selectionSoloRestore)
				m_selectionSoloRestore(context);
			throw;
		}
		return transportStatus();
	}

	void AudioEngine::registerTransportCommands(Engine& engine)
	{
		// Every transport command returns the transport's state and announces it with transport.changed. While the
		// device runs, the audio thread applies the request at its next block; until then the position is where a
		// locate goes.
		const auto command = [this, &engine](const char* name, const char* description, const char* parameters,
								 std::function<void(const Json&)> handle)
		{
			engine.registerCommand(
				{name, 1, description, parameters != nullptr ? Json::parse(parameters) : noParameters(),
					transportSchema(), false},
				[this, command = std::string(name), handle = std::move(handle)](CommandContext& context)
				{
					const Json before = m_transportHook ? transportStatus() : Json();
					handle(context.parameters());
					if (command == "transport.set" || command == "transport.toggle")
						rememberTransportModes(context);
					if (m_device && m_directMonitoring)
						routeDirectly(m_snapshots.latest(),
							devicePorts(m_snapshots.latest().busses, m_inputPorts, m_outputPorts));
					Json result = transportStatus();
					context.emit("transport.changed", result);
					if (m_transportHook) // a stopped or jumping playback punches running write passes out
						m_transportHook(context, command, before, result);
					return result;
				});
		};
		command("transport.play",
			"Starts playback from the project cursor, or per startMode from the left locator (cycleStart), the current "
			"selection's start (selection) or the selection's start or the left locator without one "
			"(selectionOrCycleStart), less the pre-roll if preRoll is on (not before the project start); in arranger "
			"mode a start outside the chain's events starts at the chain's first step instead. While playing it does "
			"nothing, except that it ends a Repeat Forever loop: playback then goes on with the next chain step, or "
			"past the chain if the looping step is the last one.",
			nullptr, [this](const Json&) { startPlayback(); });
		// Lock Record: a recording doesn't stop or punch out by these commands unless that is confirmed. Also one that
		// the audio thread punched in on its own and the command thread hasn't taken over yet (recordingNow).
		const auto unlocked = [this](const Json& parameters, bool punchOut)
		{
			require(parameters.value("confirmed", false) || !m_transport.settings().lockRecord ||
					!m_transport.recordingNow(),
				std::string("recording is locked: ") + (punchOut ? "punch out" : "stop it") +
					" with confirmed, or unlock it with transport.set lockRecord false first");
		};
		command("transport.stop",
			"Stops playback and recording. With midi.resetOnStop on, resets MIDI instruments and open output ports "
			"at the next audio block. With returnToStart the cursor goes back to where playback started or was "
			"last located to. While lockRecord is on (see transport.set), a recording stops only with confirmed: the "
			"user confirmed it. A recording's takes come into the project later, not with this command: once the "
			"input still on its way has come in and the files are closed, the engine runs recording.add, which "
			"announces recording.added; a file that can't be created or written is announced with recording.failed, "
			"and input that was lost as the disk didn't keep up with recording.inputLost (see recording.get). "
			"Wait for recording.added before project.save, or send recording.finish instead of this command, or the "
			"project is saved without the takes; recording.added follows "
			"unless no file could be written, which only recording.failed reports. project.load, project.new, "
			"project.revert or project.close before it drop them with recording.failed, and their files stay in the "
			"old project's media folder.",
			R"({"type": "object", "additionalProperties": false, "properties": {"confirmed": {"type": "boolean"}}})",
			[this, unlocked](const Json& parameters)
			{
				unlocked(parameters, false);
				stop();
			});
		engine.registerCommand(
			{"recording.finish", 1,
				"Ends a recording before what would lose its takes, such as project.save, project.load, project.close "
				"or quitting, and returns with recording.add on its way: the next command finds them in the project. "
				"Stops the transport as transport.stop does if it records or will record on its own (a count-in, a "
				"punch in), also with confirmed while lockRecord is on, and waits until the input still on its way has "
				"come in and the files are closed. While the audio device stands, no more input comes, and the "
				"recording ends with what did. Without a recording it does nothing. finished is false if that took "
				"longer than 10 seconds, as with a disk that doesn't answer: the takes still come with "
				"recording.added, unless another project is open by then or the engine has ended.",
				Json::parse(R"({"type": "object", "additionalProperties": false, "properties": {
					"confirmed": {"type": "boolean"}}})"),
				Json::parse(R"({"type": "object", "properties": {"finished": {"type": "boolean"}},
					"required": ["finished"]})"),
				false},
			[this](CommandContext& context)
			{
				const bool stops = m_transport.recordsOrWill() || m_recordWhenLocked;
				if (stops)
					context.call("transport.stop", context.parameters());
				else if (!m_recorder.busy())
					context.leaveOutOfLog();
				return Json{{"finished", finishRecording()}};
			});
		command("transport.record",
			"Starts recording (record true, the default), refused while a record-enabled track is locked (track.set "
			"lock): playback starts as with transport.play if it stood, and "
			"recording where playback would start without the pre-roll, or where recordStart (transport.set) says; or "
			"recording punches in where it plays. While a recording runs it does nothing, or with recordMode reRecord "
			"throws that recording away and starts it again from where it started, with the pre-roll and the count-in; "
			"its files stay in the pool (recording.discarded). With "
			"punchIn before the punch in position, recording starts at the punch in position instead. From stop, with "
			"the metronome's count-in on (metronome.set countIn), the metronome counts in first and playback starts at "
			"the exact sample where the count-in ends; transport.stop ends a count-in. record false punches out "
			"and playback goes on, while lockRecord is on only with confirmed; the takes come later, with "
			"recording.added, as "
			"for transport.stop. Record-enabled tracks may monitor their input "
			"meanwhile, by the user setting audio.autoMonitoring (see channel.set).",
			R"({"type": "object", "additionalProperties": false, "properties": {"record": {"type": "boolean"},
				"confirmed": {"type": "boolean"}}})",
			[this, unlocked](const Json& parameters)
			{
				const bool on = parameters.value("record", true);
				if (!on || m_transport.settings().recordMode == RecordMode::ReRecord)
					unlocked(parameters, true);
				record(on);
			});
		command("transport.toggle",
			"Stops playback if it plays (including MIDI reset with midi.resetOnStop on), otherwise starts it. "
			"With setting, switches that on or off instead: cycle, "
			"punchIn, punchOut, lockPunchToLocators, preRoll, postRoll, metronome, returnToStart, videoFollowsEditing "
			"(see "
			"transport.set), "
			"or record (on "
			"as transport.record, "
			"off punches out, or with recordMode reRecord starts the recording again as transport.record does, or "
			"cancels a recording that waits for its own start; with punchIn on, playback still "
			"punches in at the punch in position). While lockRecord is on, it neither stops nor punches out a "
			"recording unless it gets confirmed.",
			R"({"type": "object", "additionalProperties": false, "properties": {"setting": {"type": "string",
				"enum": ["cycle", "punchIn", "punchOut", "lockPunchToLocators", "preRoll", "postRoll", "metronome",
					"returnToStart", "videoFollowsEditing", "record"]},
				"confirmed": {"type": "boolean"}}})",
			[this, unlocked](const Json& parameters)
			{
				const std::string setting = parameters.value("setting", "");
				if (setting == "record")
				{
					// Also while it waits for where it starts, during the pre-roll (#583), or for the timecode to
					// lock while MMC master waits: off cancels it.
					const bool on = m_transport.recording() || m_transport.countingIn() || m_transport.recordWaits() ||
						m_recordWhenLocked;
					if (on)
						unlocked(parameters, true);
					// Re-Record: Record starts the recording that runs again.
					const bool again = m_transport.recording() && !m_transport.countingIn() &&
						m_transport.settings().recordMode == RecordMode::ReRecord;
					record(!on || again);
					return;
				}
				if (!setting.empty())
				{
					TransportSettings settings = m_transport.settings();
					bool* value = &settings.metronome;
					if (setting == "cycle")
						value = &settings.cycle;
					else if (setting == "punchIn")
						value = &settings.punchIn;
					else if (setting == "punchOut")
						value = &settings.punchOut;
					else if (setting == "lockPunchToLocators")
						value = &settings.lockPunchToLocators;
					else if (setting == "preRoll")
						value = &settings.preRoll;
					else if (setting == "postRoll")
						value = &settings.postRoll;
					else if (setting == "returnToStart")
						value = &settings.returnToStart;
					else if (setting == "videoFollowsEditing")
						value = &settings.videoFollowsEditing;
					*value = !*value;
					setTransportSettings(settings);
					return;
				}
				if (m_transport.playing())
				{
					unlocked(parameters, false);
					stop();
				}
				else
				{
					startPlayback();
				}
			});
		command("transport.locate",
			"Moves the project cursor to a position in samples, 0 to 2^48, by seconds from where it is (back if "
			"negative, not before the project start or past 2^48 samples: the transport bar's rewind and forward), or "
			"to a target: projectStart, projectEnd (the end of the last event, at most 2^48 samples), leftLocator, "
			"rightLocator, or selectionStart or selectionEnd (the project window's selection, transport.setSelection; "
			"refused without one). While playing, playback continues from there.",
			R"({"type": "object", "additionalProperties": false, "properties": {"position": {"type": "integer",
				"minimum": 0, "maximum": 281474976710656}, "by": {"type": "number"}, "target": {"type": "string"}}})",
			[this](const Json& parameters) { locate(parameters); });
		command("transport.set",
			"Changes the given settings and keeps the rest. left and right: the locators, in samples (0 to 2^48), or "
			"\"cursor\" for the cursor position. cycle: cycle playback between the locators; with the right locator "
			"before the "
			"left one, playback skips the range instead. startMode: cursor, cycleStart (the left locator), selection "
			"(the selection's start, refused without one) or selectionOrCycleStart (the selection's start, or the left "
			"locator without one; see transport.setSelection). "
			"returnToStart: on stop, return to where playback started. lockPunchToLocators: Lock Punch Points to "
			"Locators, on by default: while it is on, the punch points are the locators; while it is off, "
			"punchInPosition and punchOutPosition (samples, 0 to 2^48, or \"cursor\" for the cursor position) are "
			"the punch points, independent of the locators; while locked, punchInPosition and punchOutPosition given "
			"here are ignored. punchIn: playback that reaches the punch in position "
			"starts recording there. punchOut: recording that reaches the punch out position ends there and playback "
			"goes on, or stops with the user setting audio.stopAfterPunchOut, unless it cycles. In a cycle that "
			"punches in again (punchIn, with the punch in position between the locators) the recording stays open over "
			"the "
			"punch out instead: its takes come with recording.added when it ends, so wait for that event before "
			"project.save. preRoll and "
			"preRollAmount (samples, up to an hour at 768 kHz): playback starts that much before the cursor. postRoll "
			"and postRollAmount (the same): after an automatic punch out with audio.stopAfterPunchOut, playback goes "
			"on that much longer before it stops. Recording that "
			"punches in or out and playback that stops on their own announce transport.changed. metronome is the "
			"transport bar's switch for the metronome click (metronome.set). audioRecordMode: what a recording does to "
			"the "
			"events it overlaps on its track (see "
			"recording.add): keepHistory (the default), cycleHistoryReplace or replace. midiRecordMode: what a MIDI "
			"recording does to the MIDI parts it overlaps (see recording.add): newParts (the default), merge or "
			"replace. midiCycleRecordMode: what a MIDI cycle recording makes of its laps (see recording.add): mix "
			"(the default), overwrite, keepLast, stacked or mixStacked. recordMode: what Record does while a recording "
			"runs: punchInOut (the default) punches out, reRecord starts it again (see transport.record). recordStart: "
			"where a recording from stop starts, less the pre-roll: cursor (the default: where startMode starts "
			"playback, the project cursor), leftLocator (the left locator, or the punch in position with punchIn) or "
			"selection (the selection's start, transport.setSelection; recording is refused without one). "
			"lockRecord: Lock Record, which "
			"keeps a recording from stopping or punching out by accident: transport.stop, transport.record and "
			"transport.toggle stop it or punch out only with confirmed, and recording ignores the automatic punch out; "
			"it stays on until it is set off. A count-in isn't a recording yet: they end it without confirmed. The "
			"project file keeps the cursor, the locators, cycle, the punch points and their lock, punch in and out and "
			"the pre-roll and post-roll (project.save), which are no undo steps and don't make the project count as "
			"modified, and a new tempo keeps them at their musical positions; startMode, returnToStart, "
			"audioRecordMode, midiRecordMode and midiCycleRecordMode are kept in the user settings of those names "
			"(transport.startMode).",
			R"({"type": "object", "additionalProperties": false, "properties": {
				"left": {"type": ["integer", "string"], "minimum": 0, "maximum": 281474976710656},
				"right": {"type": ["integer", "string"], "minimum": 0, "maximum": 281474976710656},
				"punchInPosition": {"type": ["integer", "string"], "minimum": 0, "maximum": 281474976710656},
				"punchOutPosition": {"type": ["integer", "string"], "minimum": 0, "maximum": 281474976710656},
				"cycle": {"type": "boolean"}, "startMode": {"type": "string"}, "returnToStart": {"type": "boolean"},
				"punchIn": {"type": "boolean"}, "punchOut": {"type": "boolean"},
				"lockPunchToLocators": {"type": "boolean"}, "preRoll": {"type": "boolean"},
				"preRollAmount": {"type": "integer", "minimum": 0, "maximum": 2764800000}, "postRoll": {"type": "boolean"},
				"postRollAmount": {"type": "integer", "minimum": 0, "maximum": 2764800000},
				"metronome": {"type": "boolean"}, "videoFollowsEditing": {"type": "boolean"},
				"audioRecordMode": {"type": "string"}, "midiRecordMode": {"type": "string"},
				"midiCycleRecordMode": {"type": "string"},
				"recordMode": {"type": "string"}, "recordStart": {"type": "string"},
				"lockRecord": {"type": "boolean"}}})",
			[this](const Json& parameters) { setTransport(parameters); });
		command("transport.exchangeLocators", "Swaps the left and right locators.", nullptr,
			[this](const Json&)
			{
				TransportSettings settings = m_transport.settings();
				std::swap(settings.left, settings.right);
				sent(m_transport.set(settings));
			});
		engine.registerCommand(
			{"transport.setSelection", 1,
				"Sets the project window's current selection, which the selection start modes (transport.set "
				"startMode), transport.playProjectRange and transport.locate use: start and end in project samples, "
				"end at least start, "
				"or both null for nothing selected; tracks are the selected tracks, by id, that Play Selection Solo "
				"and Loop Selection Solo solo. Returns the selection as set. It changes the transport's selection, not "
				"the project: no undo step, and engine.commandLog shows it.",
				Json::parse(R"({"type": "object", "additionalProperties": false, "properties": {
				"start": {"type": ["integer", "null"], "minimum": 0, "maximum": 281474976710656},
				"end": {"type": ["integer", "null"], "minimum": 0, "maximum": 281474976710656},
				"tracks": {"type": "array", "items": {"type": "integer", "minimum": 1}}}, "required": ["start", "end"]})"),
				Json::parse(R"({"type": "object", "properties": {
				"start": {"type": ["integer", "null"]}, "end": {"type": ["integer", "null"]},
				"tracks": {"type": "array", "items": {"type": "integer"}}},
				"required": ["start", "end", "tracks"]})"),
				false},
			[this](CommandContext& context) { return setSelection(context.parameters()); });
		engine.registerCommand(
			{"transport.playProjectRange", 1,
				"Plays the current selection (transport.setSelection) as the Transport menu's Play Project Range items "
				"do (reference manual pp. 302-303). fromSelectionStart starts playback at the selection's start; "
				"fromSelectionEnd at its end; untilSelectionStart starts two seconds before the selection's start and "
				"stops there; untilSelectionEnd starts two seconds before its end and stops there; selection starts at "
				"the selection's start and stops at its end; loopSelection sets the locators to the selection, turns "
				"cycle on and plays from its start; selectionSolo and loopSelectionSolo do the same, soloing the "
				"selection's tracks during playback and restoring the solo state when playback stops. A playback that "
				"stops at a position plays through to it, also with cycle on. Refused without a selection; selection, "
				"loopSelection, selectionSolo and loopSelectionSolo also while it has no length (its start is its "
				"end).",
				Json::parse(R"({"type": "object", "additionalProperties": false, "properties": {
				"action": {"type": "string", "enum": ["fromSelectionStart", "fromSelectionEnd", "untilSelectionStart",
					"untilSelectionEnd", "selection", "loopSelection", "selectionSolo", "loopSelectionSolo"]}},
				"required": ["action"]})"),
				transportSchema(), false},
			[this](CommandContext& context)
			{
				const Json before = m_transportHook ? transportStatus() : Json();
				Json result = playProjectRange(context.parameters().at("action").get<std::string>(), context);
				if (m_device && m_directMonitoring)
					routeDirectly(
						m_snapshots.latest(), devicePorts(m_snapshots.latest().busses, m_inputPorts, m_outputPorts));
				context.emit("transport.changed", result);
				if (m_transportHook)
					m_transportHook(context, "transport.playProjectRange", before, result);
				return result;
			});
		engine.registerCommand(
			{"transport.update", 1,
				"Takes over what the audio thread changed on its own: recording that punched in or out at the "
				"punch points, and playback that stopped after a punch out, and announces it with transport.changed. "
				"The engine runs it itself when the audio thread played or recorded differently or applied a request; "
				"runs that change nothing stay out of engine.commandLog.",
				noParameters(), transportSchema(), false},
			[this](CommandContext& context)
			{
				const Json before = m_transportHook ? transportStatus() : Json();
				if (!syncTransport(&context))
				{
					context.leaveOutOfLog(); // the engine's own run that changed nothing
					return transportStatus();
				}
				Json result = transportStatus();
				context.emit("transport.changed", result);
				if (m_transportHook) // playback that stopped on its own punches write passes out
					m_transportHook(context, "transport.update", before, result);
				return result;
			});
		engine.registerCommand(
			{"transport.get", 1,
				"Whether playback and recording run, the project cursor in samples, where the last playback started "
				"(start, in samples, without the pre-roll), the locators and the modes. "
				"After a locate the cursor is where it goes, even before the audio thread has applied it. countingIn: "
				"the metronome counts in before a recording from stop (see transport.record); meanwhile playing is "
				"true, and recording is whether recording starts where playback starts. recordWaiting: a recording "
				"waits for where it starts, the end of the pre-roll or the punch in position, or for the incoming "
				"timecode to lock while MMC master waits (sync.set machineControl); meanwhile "
				"recording is false, and transport.toggle with record cancels it. laps: how often cycle playback "
				"jumped from the right locator to the left one so far, counted on: a write pass that sees it change "
				"has reached the right locator (reference manual p. 885). locates: how many locates were sent so far, "
				"counted on as a queued write's stale stamp is compared with it; the arranger chain's own turns don't "
				"count. arrangerJumps: how often the arranger chain turned while playing so far, counted on the same "
				"way, with arrangerJumpFrom, where the last turn jumped from: a write pass that sees it change punches "
				"out where playback was (p. 894).",
				noParameters(), transportSchema(), true},
			[this](CommandContext&) { return transportStatus(); });
	}
}
