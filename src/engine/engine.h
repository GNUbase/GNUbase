// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audio/linksession.h"
#include "engine/clock.h"
#include "engine/jobs/jobs.h"
#include "engine/media/audiocd.h"
#include "engine/plugins/slotinstances.h"
#include "engine/schema.h"
#include "platform/audio/device.h"
#include "platform/midi/port.h"
#include "platform/rt/snapshotpublisher.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace gnubase::engine
{
	class AudioEngine;
	class AudioFileReader;
	class Jobs;
	struct MeterFrame;
	class ProjectModel;

	namespace plugins
	{
		class HostManager;
		class PluginManager;
	}
	struct RenderSnapshot;

	namespace processors
	{
		struct Sample;
		struct WarpStyle;
	}

	namespace peaks
	{
		class PeakCache;
	}

	namespace settings
	{
		class Store;
	}

	using RequestId = uint64_t;

	// GNUbase version, e.g. "0.1.0".
	const char* version();

	// What a command does and takes. MCP tools and Lua bindings are generated from it.
	struct CommandInfo
	{
		std::string name; // "area.action", e.g. "transport.play"
		int version = 1;  // raised when the parameters or the result change incompatibly
		std::string description;
		Json parameters = Json{{"type", "object"}, {"additionalProperties", false}}; // JSON schema
		Json result = Json::object();                                                // JSON schema
		// Never changes the project or adds an undo step; may write files when writesFiles is set.
		bool query = false;
		// A query whose calls take what they return from a queue all clients share (midi.capture), so a second
		// read gets other data. MCP lists it as a tool only, not as a resource.
		bool consumes = false;
		// A query that creates or overwrites a file at a caller-given path; it stays out of the undo history,
		// but MCP doesn't mark it read-only or list it as a resource.
		bool writesFiles = false;
	};

	// A change announced by a command. Every client receives it.
	struct Event
	{
		std::string name;      // e.g. "track.changed"
		Json data;             // what changed: object ids and properties
		RequestId request = 0; // the command that caused it
	};

	// The outcome of a command, sent to the client that sent it.
	struct Result
	{
		RequestId request = 0;
		Json value;        // what the command returned; null if it failed
		std::string error; // why it failed; empty if it succeeded

		bool ok() const { return error.empty(); }
	};

	using Message = std::variant<Result, Event>;

	// Thrown by a command handler to fail the command with a message for the client.
	class CommandError : public std::runtime_error
	{
	public:
		using std::runtime_error::runtime_error;
	};

	class Engine;

	// What a command handler gets while it runs on the command thread.
	class CommandContext
	{
	public:
		// A command run inside another one, as in a transaction, has the outer command's context as outer.
		explicit CommandContext(const Json& parameters, CommandContext* outer = nullptr)
			: m_parameters(parameters), m_outer(outer)
		{
		}

		// Checked against the command's parameter schema.
		const Json& parameters() const { return m_parameters; }

		// Announces a change. Clients receive it before the command's result, and not at all if the command fails.
		// Inside another command, the outer command announces it.
		void emit(std::string name, Json data = Json::object())
		{
			if (m_outer != nullptr)
				m_outer->emit(std::move(name), std::move(data));
			else
				m_events.push_back({std::move(name), std::move(data)});
		}

		// Runs another command as part of this one and returns its result, e.g. for a marker command that moves the
		// transport. The parameters and the result are checked against the command's schemas; the command's events
		// are announced with this command's, and if it fails, this one fails with the reason. Commands that change
		// the project record their own undo step, so call only commands outside the document this way.
		Json call(const std::string& command, const Json& parameters = Json::object());

		// Drops this command's buffered events of a name, including inner commands' events, so a compound command
		// can announce its final state once instead of the states it passed through.
		void discardEvents(const std::string& name);

		// The names of the events this command announced so far, inner commands' included, each once, in the order
		// they were first announced. Empty inside another command, which may announce more after it.
		std::vector<std::string> eventNames() const;

		// Leaves the command out of engine.commandLog: for a command that the engine runs on its own and that changed
		// nothing, such as a try to open a lost audio device again. Inside another command, the outer one decides.
		void leaveOutOfLog()
		{
			if (m_outer == nullptr)
				m_unlogged = true;
		}

		// For a command registered with ProjectModel::addEdit that found nothing to change, such as a settings command
		// given the values the project has: the project's revision stays, so that it doesn't count as modified, no
		// undo step is recorded and no snapshot is published, and addEdit puts the project back as it was before the
		// command. The command must have changed nothing and emitted nothing but announcements of what it didn't do,
		// such as recording.add's recording.failed. Inside another command, the outer one decides; a transaction marks
		// itself unchanged when every command in it marked unchanged.
		void markUnchanged() { m_unchanged = true; }
		bool unchanged() const { return m_unchanged; }
		// For a command registered with ProjectModel::addEdit whose change history doesn't record, such as the
		// automatic hitpoint detection's result (clip.setHitpoints with step false, from a job the engine started):
		// the change announces and publishes as usual, but no undo step is recorded and the redo history stays.
		// Only a command the engine posted itself can mark this (internal). Inside another command, the outer one
		// decides.
		void markUnrecorded()
		{
			if (m_outer == nullptr && m_internal)
				m_unrecorded = true;
		}
		bool unrecorded() const { return m_unrecorded; }
		// For a command registered with ProjectModel::addEdit that only follows what a plugin reported, such as the
		// values a plugin's own changes set in the document's parameter list: those are no part of the undo step, so a
		// plugin's own changes don't record a step of their own, and undo doesn't set them back.
		void ignorePluginParameters() { m_ignorePluginParameters = true; }
		bool ignoresPluginParameters() const { return m_ignorePluginParameters; }
		// For a command registered with ProjectModel::addEdit that replaced the project with a new one, opening it
		// as project.new does: the new project publishes and clears the undo history itself, so the command records
		// no undo step of its own. Inside another command, the outer one decides.
		void markProjectOpened()
		{
			if (m_outer != nullptr)
				m_outer->markProjectOpened();
			else
				m_opened = true;
		}
		bool projectOpened() const { return m_opened; }
		// Engine-posted work can finish its own jobs; clients cannot invoke those completion handlers.
		bool internal() const { return m_outer != nullptr ? m_outer->internal() : m_internal; }
		bool nested() const { return m_outer != nullptr; }

		// Retains cleanup until the outermost command succeeds, including transaction and render-lock checks.
		// The callback must not throw. Successful commands keep their files for undo/redo.
		void onFailure(std::function<void()> cleanup)
		{
			if (m_outer != nullptr)
				m_outer->onFailure(std::move(cleanup));
			else
				m_failureCleanup.push_back(std::move(cleanup));
		}

		// If the command fails, leaves the failure out of engine.commandLog and the error log: for a command that the
		// engine runs on its own and whose failure was reported already, such as a due auto save that fails again.
		// Inside another command, the outer one decides.
		void failQuietly()
		{
			if (m_outer == nullptr)
				m_quietFailure = true;
		}

	private:
		friend class Engine;

		const Json& m_parameters;
		CommandContext* m_outer = nullptr;
		Engine* m_engine = nullptr; // set on the outermost context
		std::vector<Event> m_events;
		std::vector<std::function<void()>> m_failureCleanup;
		bool m_internal = false;
		bool m_unchanged = false;              // markUnchanged
		bool m_unrecorded = false;             // markUnrecorded
		bool m_ignorePluginParameters = false; // ignorePluginParameters
		bool m_opened = false;                 // markProjectOpened
		bool m_unlogged = false;               // leaveOutOfLog
		bool m_quietFailure = false;           // failQuietly
	};

	using CommandHandler = std::function<Json(CommandContext& context)>;

	namespace detail
	{
		struct Mailbox;
	}

	// The only way into the engine. Commands run one at a time on the engine's command thread; clients (UI, MCP
	// server, Lua, tests) send them and receive results and events through a Client. Commands, results and events are
	// JSON, so the same API works in-process, over MCP and from Lua. Meters and the playback position do not go
	// through here: the audio thread writes them into lock-free buffers that clients read once per frame.
	class Engine
	{
	public:
		// The audio engine plays through devices of these backends and takes MIDI from the ports of these MIDI
		// backends. The user settings are read from and saved to the settings folder (files::settingsDirectory() is
		// the user's); without one, they are kept in memory only, as in tests. With factorySettings (the safe start
		// mode's Disable program preferences) the files of the active profile (settings::g_profileFiles) are left
		// alone and their settings kept in memory, while the recent projects, templates and the like are in the folder
		// as usual. With deactivated (--no-third-party-plugins, reference manual p. 1586), third-party plugins don't
		// load and no plugin scan runs at startup.
		explicit Engine(std::vector<std::unique_ptr<audio::Backend>> backends = audio::makeBackends(),
			const std::filesystem::path& settingsDirectory = {},
			std::vector<std::unique_ptr<gnubase::midi::Backend>> midiBackends = gnubase::midi::makeBackends(),
			bool factorySettings = false, bool deactivated = false);
		~Engine();
		Engine(const Engine&) = delete;
		Engine& operator=(const Engine&) = delete;

		// Throws std::logic_error if the name is taken.
		void registerCommand(CommandInfo info, CommandHandler handler);

		// Queues a command from the engine's own threads, e.g. when an audio driver asks for a reset. Its events
		// reach every client; its result goes nowhere, and a failure is logged. Not for audio threads.
		void post(std::string command, Json parameters = Json::object());

		// The same, and done gets the command's result on the command thread, such as when a background job changes
		// the project with a command. Once the engine stops, done gets an error instead, for commands that didn't run.
		// done must be quick and must not call the engine.
		void post(std::string command, Json parameters, std::function<void(Result result)> done);

		// Whether a command of that name waits to run; the one that runs now doesn't count. A thread that posts what it
		// sees again and again asks this first, so that a busy command thread has one of its commands to run and not
		// one for each time it looked (#3172). Not for audio threads.
		bool waits(const std::string& command) const;

		// Announces an event from one of the engine's own threads, such as a background job's progress. Every client
		// receives it. Not for audio threads.
		void broadcast(std::string name, Json data = Json::object());

		// Every registered command, sorted by name. The engine.commands query returns the same as JSON.
		std::vector<CommandInfo> commands() const;

		// The project's render snapshots, published after every command that changes the project. The audio thread
		// is their only reader.
		rt::SnapshotPublisher<RenderSnapshot>& renderSnapshots();

		// The plugin host processes and the plugins that run in them.
		plugins::HostManager& pluginHosts();
		// The plugin manager window's data: the known plugins, the blocklist, hidden plugins and the collections.
		plugins::PluginManager& pluginManager();
		// Command thread: prepare a render from the current snapshot, or of project (the project as JSON) if given, or
		// start background work.
		Jobs::Work prepareMixdown(const Json& parameters, const std::optional<Json>& project = std::nullopt);
		Json startJob(std::string kind, Jobs::Work work);
		bool jobCancelled(JobId job) const;

		// The folder of the user settings; empty when they are kept in memory only. Features whose user settings
		// have files of their own, such as the quantize presets, keep them there.
		const std::filesystem::path& settingsDirectory() const { return m_settingsDirectory; }
		// The folder of the active profile's files (settings::g_profileFiles): the settings folder, or empty when
		// they are kept in memory, also with factorySettings.
		const std::filesystem::path& profileDirectory() const { return m_profileDirectory; }

		// Changes a user setting that holds a collection as part of a command, such as one port's entry of
		// audio.portSettings: change gets the value that the settings file has now (settings::Store::modify), so what
		// another GNUbase process saved meanwhile stays. If the value changed, emits settings.changed and applies the
		// settings, as settings.set does, which sends the ports of changed port settings (audio.portsChanged,
		// midi.changed). Returns the new value; throws like settings.set. Command thread only.
		Json modifySetting(
			CommandContext& context, std::string_view key, const std::function<Json(const Json& value)>& change);

		// The current value of a user setting, as settings.get returns it. Command thread only.
		const Json& setting(std::string_view key) const;

		// Changes several user settings as part of a command, values by key, in one write of the settings file
		// (settings::Store::set): all of them or none. If any changed, emits settings.changed with those and applies
		// the settings, as settings.set does. Throws like settings.set. Command thread only.
		void setSettings(CommandContext& context, const Json& values);

		// The project cursor in samples, where the audio thread last moved it or a locate puts it, read without a
		// command and without waiting: for the UI to read once a frame while playing. Not for audio threads.
		int64_t playbackPosition() const;

		// Whether the transport plays, counts in to a recording or records, read without a command, as
		// playbackPosition is. Not for audio threads.
		bool transportRunning() const;

		// Every meter at once, without a command and without JSON, for the UI to read once a frame: the levels of the
		// channels in frame.channels, the main mix and its loudness (audio/meters.h). Each peak is the largest since
		// the last read, so none between two frames goes unseen; meant for one reader. Not for audio threads.
		void readMeters(MeterFrame& frame);

		// The time that the engine's timed work goes by, such as due auto saves. Only the engine starts and stops it.
		const Clock& clock() const { return m_clock; }

		// For tests: moves the engine's clock forward and returns once its tick ran (Clock::advance), so that whatever
		// the tick queued, such as a due auto save, is queued before what the test does next.
		void advanceClock(Clock::Duration by) { m_clock.advance(by); }
		// For tests: stops the engine's clock where it is, so that only advanceClock moves it on (Clock::hold).
		void holdClock() { m_clock.hold(); }
		// For tests: reads the samplers' samples asked for from now on with read instead of processors::sharedSample,
		// e.g. to hold a read back (AudioEngine::setSampleReader). Any thread.
		void setSampleReader(std::function<std::shared_ptr<const processors::Sample>(const std::string& path)> read);
		// For tests: stretches the samplers' warped samples asked for from now on with stretch instead of the offline
		// stretcher, e.g. to hold a stretch back (AudioEngine::setWarpStretcher). Any thread.
		void setWarpStretcher(std::function<std::shared_ptr<const processors::Sample>(
				const processors::Sample& source, const processors::WarpStyle& style)>
				stretch);
		// For tests: lists these CD drives, such as a fake one, instead of the OS's (cd::drives); set it before the
		// audioCd commands run.
		void setCdDrives(CdDrives drives) { m_cdDrives = std::move(drives); }
		const CdDrives& cdDrives() const { return m_cdDrives; }
		// Substitute the plugin factory for tests: for private renders and for the live slots' plugins made from now
		// on, instrument slots included (#73). Set before issuing render commands.
		void setRenderPluginFactory(plugins::SlotInstances::Factory factory);
		// For tests: makes the Ableton Link session, instead of the network's; set it before Link is switched on.
		void setLinkFactory(LinkFactory factory);
		// For tests: how long an offline render waits for the samplers' samples before it logs a warning and waits
		// again, 30 s unless set, 20 rounds at most before it fails (AudioEngine::setOfflineSampleWait). Any thread.
		void setOfflineSampleWait(std::chrono::milliseconds wait);
		// For tests: how long an offline render waits before each block for the disk streams before it fails, 30 s
		// unless set (AudioEngine::setOfflineStreamWait). Any thread.
		void setOfflineStreamWait(std::chrono::milliseconds wait);
		// For tests: opens the audio files that tracks, auditions and exports stream with open instead of
		// AudioFileReader::open, e.g. as a disk that doesn't answer; call it while no command runs.
		void setOpenFile(std::function<std::unique_ptr<AudioFileReader>(const std::string& path)> open);
		// For tests: calls hook on a job's thread after each job.progress the job sends, outside every lock, e.g. to
		// hold the job there until the test ran what must come before the job goes on (tests/testutils/heldjob.h).
		// Events and commands go on meanwhile, unlike in a Listener that blocks; job.cancel, project.load and
		// project.new don't wait for a job that the hook holds, but the engine's shutdown does, as it joins every job's
		// thread. An exception from the hook comes out of the job's JobContext::progress, as if its work threw it
		// there: uncaught, a std::exception ends the job as failed, JobCancelled as cancelled. Empty for none. Any
		// thread.
		void setJobProgressHook(std::function<void(uint64_t job, const std::string& kind)> hook);
		// For tests: the next graph build runs while a block of this many frames, at most the block size, is in flight
		// on the graph from before, as the audio thread's may be: it has taken its graph, and plays it once all of the
		// build is published. Only on the dummy device while it is stopped. Set it between commands.
		void renderAcrossNextGraph(uint64_t frames);
		// For tests: how many graphs the engine has built so far.
		uint64_t graphBuilds() const;
		// For tests: with the user setting audio.prefetch on, blocks wait for a prefetch thread as long as it takes, so
		// that the output doesn't depend on the machine's load, and audio.render processes inserts ahead on those
		// threads too, as a running device does. Set it between commands while no device runs.
		void waitForPrefetch(bool wait);
		// For tests: calls hook on the audio engine's cue thread whenever a device start starts it (each one:
		// audio.start, audio.setDevice on a running device, a reset, a reconnect, a fallback, the restart after an
		// offline mixdown), when the thread first runs and before it reads anything, e.g. to hold it back until what
		// the test sends right after audio.start has reached the audio thread (tests/testutils/heldcuethread.h, #1889).
		// The thread takes its starting counts of transport changes and MIDI input before the device starts, so what
		// the audio thread does meanwhile is still announced (#1886). audio.stop, and so the engine's shutdown, wait
		// for a hook that holds the thread. The thread gets a copy: a new hook applies from the next start on. Empty
		// for none. Any thread.
		void setCueStartHook(std::function<void()> hook);
		// For tests: calls hook on the command thread in every locate while a device is set (transport.locate,
		// audition.scrub of a track while the transport plays, an arranger jump), after the locate has cued the
		// streams at its position and before it sends itself to the audio thread, e.g. to let the cue thread cue
		// meanwhile, which then cues as the locate does (#1136). Empty for none. Any thread.
		void setLocateCuedHook(std::function<void()> hook);
		// For tests: calls hook on the command thread with the name of each command once it ran, before its events and
		// its result go out, e.g. to let a job go on between what a job.get read and its answer, as a busy machine can
		// schedule the threads (#2172). Empty for none. Any thread.
		void setCommandRanHook(std::function<void(const std::string& command)> hook);

	private:
		friend class Client;
		friend class CommandContext;
		friend class Listener;

		struct Command
		{
			CommandInfo info;
			CommandHandler handler;
		};

		struct Request
		{
			RequestId id = 0;
			std::string command;
			Json parameters;
			std::shared_ptr<detail::Mailbox> sender;
			std::function<void(Result result)> done; // for a posted command that wants its result
		};

		void run();
		void execute(Request& request);
		void sendRemoteFeedback(CommandContext& context); // ProjectModel::sendRemoteFeedback, logging a failure
		// Gives the project the cycle of a transport status, as the editors' track loops start anew with it (#719).
		void followCycle(const Json& transport);
		std::shared_ptr<const Command> find(const std::string& name) const; // throws CommandError if unknown
		Json runInside(const std::string& command, const Json& parameters, CommandContext& outer);
		// Hands the user settings to the parts of the engine that use them; with context, announces the events they
		// cause.
		void applySettings(CommandContext* context = nullptr);
		// Hands the project model its user settings, those asked for.
		void applyAutomationSettings(bool followsEvents, bool writeMode, CommandContext* context = nullptr);
		// After a command changed the user settings with these keys: applies them and emits the events that follow.
		void settingsChanged(CommandContext& context, const std::vector<std::string>& keys);

		const std::filesystem::path m_settingsDirectory;
		const std::filesystem::path m_profileDirectory;
		mutable std::mutex m_mutex; // guards everything below except the thread
		std::map<std::string, std::shared_ptr<const Command>> m_commands;
		std::deque<Request> m_requests;
		std::vector<std::shared_ptr<detail::Mailbox>> m_clients;
		std::function<void(const std::string& command)> m_commandRanHook; // for tests; empty for none
		std::deque<Json> m_commandLog; // the newest commands that aren't queries; only the command thread uses it
		uint64_t m_hostMenuRevision = ~uint64_t{0}; // the project revision of the plugin menus' snapshot
		RequestId m_nextRequest = 1;
		bool m_stopping = false;
		std::condition_variable m_wake;
		Clock m_clock;                                   // ticks to ask for due auto saves (project.autoSave)
		std::unique_ptr<Jobs> m_jobs;                    // background work such as backups
		std::unique_ptr<plugins::HostManager> m_plugins; // outlives the audio engine, whose graphs may hold plugins
		std::unique_ptr<plugins::PluginManager> m_pluginManager; // the plugin manager window's data (#117)
		std::unique_ptr<settings::Store> m_settings;             // the user settings; only the command thread uses them
		std::unique_ptr<ProjectModel> m_project;                 // only the command thread touches the document
		std::unique_ptr<AudioEngine> m_audio;      // plays the project; only the command thread changes it
		std::unique_ptr<peaks::PeakCache> m_peaks; // waveform overviews of the project's media files
		CdDrives m_cdDrives;                       // what the audioCd commands read
		std::thread m_thread;
	};

	// How long Client::call waits for a result by default. Sanitizer builds run the engine several times slower, and
	// CI runs three of their tests at once, so a long command there took more than 10 s without hanging.
#ifdef GNUBASE_SANITIZED
	inline constexpr std::chrono::milliseconds g_callTimeout = std::chrono::seconds(60);
#else
	inline constexpr std::chrono::milliseconds g_callTimeout = std::chrono::seconds(10);
#endif

	// A connection to the engine. Receives the results of its own commands and every event, in order.
	// Clients must not outlive their engine.
	class Client
	{
	public:
		// The name tells the command log who sent a command: "ui", "mcp", "lua" and so on. arrived is called on the
		// thread that queues a message, whenever it queued one, e.g. to wake the UI thread; it must be quick, must not
		// block and must not call the engine.
		explicit Client(Engine& engine, std::string name = "client", std::function<void()> arrived = {});
		~Client();
		Client(const Client&) = delete;
		Client& operator=(const Client&) = delete;

		// Queues a command; its result arrives later as a message with the returned request id.
		RequestId send(std::string command, Json parameters = Json::object());

		// The next message, if there is one.
		std::optional<Message> poll();

		// The next message, waiting up to timeout for it.
		std::optional<Message> wait(std::chrono::milliseconds timeout);

		// Sends a command and waits for its result. Other messages stay queued for poll and wait.
		Result call(
			std::string command, Json parameters = Json::object(), std::chrono::milliseconds timeout = g_callTimeout);

	private:
		Engine& m_engine;
		std::shared_ptr<detail::Mailbox> m_mailbox;
	};

	// Calls a function for every event while it exists, instead of queueing events like a client: on the thread that
	// sends the event, before the command's result reaches its client. The function must be quick, must not block and
	// must not call the engine. For servers that hand events on to clients of their own, such as MCP sessions.
	// Listeners must not outlive their engine.
	class Listener
	{
	public:
		Listener(Engine& engine, std::function<void(const Event&)> function);
		~Listener();
		Listener(const Listener&) = delete;
		Listener& operator=(const Listener&) = delete;

	private:
		Engine& m_engine;
		std::shared_ptr<detail::Mailbox> m_mailbox;
	};
}
