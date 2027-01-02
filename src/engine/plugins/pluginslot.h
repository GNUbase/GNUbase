// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audio/performance.h"
#include "engine/automationstamp.h"
#include "engine/graph/processor.h"
#include "platform/rt/mpmcqueue.h"
#include "plugin/events.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"

#include <atomic>
#include <bitset>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gnubase::engine::plugins
{
	// A parameter of a plugin in a slot, as the plugin reported it when the engine made it, with the value it had
	// then. The document and the automation read the copy the engine sends it (PluginParameter in document.h).
	struct PluginParameter
	{
		plugin::ParamInfo info;
		double value = 0.0;
		// Whether the plugin interpolates between consecutive parameter changes (Params::paramChangesInterpolated):
		// automation ramps then reach it as breakpoints instead of sampled values.
		bool interpolates = false;
		// On a values rescan: whether the plugin's value differs from the last one the slot gave it or heard from it,
		// so its own change, e.g. a preset it loaded and told only by asking for a rescan.
		bool changed = false;
		// On a rescan: the value set for the slot before the plugin's was read, if the slot knew the parameter then.
		// One set since is newer.
		bool known = false;
		std::optional<double> set = std::nullopt;
	};

	// A parameter change or gesture the plugin made itself in a block, with what playback had at its frame, for the
	// engine's touch automation (#70). A gesture's begin, changes and end share a gesture id, which the merge key of
	// the command that writes them uses, so that they are one undo step.
	struct ParameterChange
	{
		enum class Kind : uint8_t
		{
			Value,
			GestureBegin,
			GestureEnd,
		};

		uint64_t slot = 0;
		Kind kind = Kind::Value;
		uint32_t parameter = 0;
		double value = 0.0;
		TransportStamp stamp; // the project position of the event's frame, with its lap and whether it played
		uint64_t gesture = 0; // 0 for a value that no gesture of the plugin is open for
		bool record = true;   // false for an event the plugin marked DontRecord: the value follows, automation doesn't
	};

	// Appends a graph event to a plugin's events, at the offset clamped to the block of `frames`: notes (drumSound as
	// plugin::Event::DrumSound, which toGraphEvent reads back) and parameter changes as plugin events, the other MIDI
	// messages as MIDI 1.0 bytes (a program change after its bank select) and SysEx with its bytes copied. Real-time
	// safe.
	// With midi2, for a note port that takes MIDI 2.0 (a MIDI effect's, #1380), the other MIDI messages are MIDI 2.0
	// universal MIDI packets instead, at the graph's full resolution, and a program change carries its bank.
	void convertEvent(
		const graph::ProcessEvent& event, uint32_t frames, plugin::EventList& out, bool midi2 = false) noexcept;

	// A plugin's event of list as a graph event: notes, parameter changes, note expressions, MIDI 2.0 channel voice
	// messages and SysEx, whose bytes stay in list. False for the others (MIDI 1.0, other namespaces), which have no
	// graph event. Real-time safe.
	bool toGraphEvent(const plugin::Event& event, const plugin::EventList& list, graph::ProcessEvent& out) noexcept;

	// The transport segments a plugin gets per block at most, as many as a host process passes on.
	inline constexpr size_t g_maxTransportSegments = 64;

	// The smallest sub-block for parameter automation (plugin::g_minParameterSubBlock).
	inline constexpr uint32_t g_minParameterSubBlock = plugin::g_minParameterSubBlock;

	// A block's transport as the plugin's segments, as many as fit in segments: a stopped segment while stopped and for
	// the frames before a count-in ends, then the block's segments, and a new one where a point of the project's
	// tempo map is (TransportBlock::tempoMap, at the sample rate). Each has the tempo at its first frame, which under a
	// ramp changes within it; without a tempo map or sample rate, the block's. Returns how many there are, at least
	// one. Real-time safe.
	uint32_t convertTransport(const graph::TransportBlock& transport, double sampleRate,
		std::vector<plugin::TransportSegment>& segments) noexcept;

	// A plugin's text for a parameter value, or the value its text names, and whether its plugin got no answer to the
	// query (e.g. its host timed out or is gone), so the caller shouldn't ask it again for the rest of the command.
	struct ParameterText
	{
		std::optional<std::string> text;
		bool unanswered = false;
	};

	struct ParameterNumber
	{
		std::optional<double> value;
		bool unanswered = false;
	};

	// The processor of a plugin slot node (graph::NodeKind::PluginSlot): hosts any plugin::Plugin, a built-in one or
	// a remote plugin::remote::RemotePlugin, so the graph doesn't know the difference (docs/plugin-api.md). The engine
	// activates the plugin in a job before a graph with the slot is compiled; otherwise compiling the graph does. Per
	// block it passes the node's audio to the plugin's main input port, its events as plugin events and the transport
	// as transport segments, and the main output port back as the node's audio. The node's side-chain buses go to the
	// plugin's side-chain inputs, in their order; other ports get silence. A block the plugin fails
	// (ProcessStatus::Error, which a remote plugin also returns once its host crashed or hung) outputs silence. A
	// bypassed slot processes the plugin and outputs its input, delayed by the plugin's latency. Events that don't fit
	// its event lists are dropped, and it logs how many in the first block that drops them.
	//
	// Threads: [main] calls are the plugin's main thread, the plugin job thread in the engine. activate, deactivate and
	// destroy may only happen while no graph processes the slot; the others, such as loadPreset, at any time: what the
	// audio thread reads of the parameters is never changed or freed under it (ParameterTable).
	class PluginSlot final : public graph::Processor
	{
	public:
		// The plugin is initialized. The slot reports the parameter changes and gestures it makes itself to `changes`,
		// an engine-wide queue (AudioEngine), as ParameterChange records; without one they go nowhere (a mixdown).
		explicit PluginSlot(std::unique_ptr<plugin::Plugin> plugin, uint64_t slot = 0,
			rt::MpmcQueue<ParameterChange>* changes = nullptr);
		~PluginSlot() override;

		plugin::Plugin& plugin() const { return *m_plugin; }

		// [command thread] The plugin's parameters as it reported them when the engine made it, after it loaded a
		// state and after each rescan, with their values then. A plugin's Params calls only happen on its main thread,
		// so the slot keeps the copy.
		std::vector<PluginParameter> parameters() const;
		// [main] Reads the plugin's parameters again after HostParams::rescanParams: names, modules, flags, ranges and
		// values. A value the host set with setParameters stays set and isn't sent back to the plugin. A parameter
		// list that changed (ids or order) is applied only while the plugin is inactive. False without a Params
		// extension, for a failed plugin or for a list change while active.
		bool refreshParameters(uint32_t what);
		// [main] The plugin's own text for a parameter value, or nullopt if it has no text conversion or doesn't
		// convert this value (Params::paramValueToText). A failed plugin is not asked.
		ParameterText paramValueToText(uint32_t param, double value) const;
		// [main] The value the plugin's own text names, or nullopt if it has no text conversion or doesn't parse it
		// (Params::paramTextToValue). A failed plugin is not asked.
		ParameterNumber paramTextToValue(uint32_t param, std::string_view text) const;
		// [main] The plugin's remote control pages (RemoteControls::remoteControlsPages), or none without the
		// extension. A failed plugin is not asked.
		std::vector<plugin::RemoteControlsPage> remoteControlsPages() const;
		// [main] The names of the plugin's keys (NoteNames::noteNames), or none without the extension or once the
		// plugin failed.
		std::vector<plugin::NoteName> noteNames() const;
		// [main] The key switches of the preset the plugin has loaded (KeySwitches::keySwitches), asked each time, or
		// none without the extension or once the plugin failed.
		std::vector<plugin::KeySwitch> keySwitches() const;
		// [main] The note expressions the plugin lists for a note port and channel (NoteExpressions::noteExpressions),
		// without the mistakes a proxy leaves out: broken ids, ranges or defaults (#1516). None without the extension
		// or once the plugin failed.
		std::vector<plugin::NoteExpressionInfo> noteExpressions(uint32_t port, uint32_t channel) const;

		// [command thread] The plugin's audio output ports, as they were when it was made or last activated. Only the
		// one that plays as the node's audio is flagged Main, whatever the plugin flags.
		std::vector<plugin::AudioPortInfo> outputPorts() const;
		// [command thread] The auxiliary input ports in side-chain index order, including disabled ports.
		std::vector<plugin::AudioPortInfo> sideChainInputs() const;
		// [command thread] Publishes the switch. Returns whether the plugin must restart to switch its ports.
		bool setSideChainEnabled(std::optional<bool> enabled);
		// [command thread] The further output ports to activate beside the main one (AudioPortsActivation), from the
		// next activate on. Returns whether they changed.
		bool setOutputs(const std::set<uint32_t>& outputs);
		// [audio] The last block of a further output port as a node's audio, or silence if the plugin didn't play it.
		void copyOutput(uint32_t port, const graph::ProcessContext& context) const noexcept;

		// [main] Activates the plugin for blocks of up to maxFrames at the sample rate, unless it is active for them
		// already, also from the reload of a failed remote plugin. Returns whether it is active.
		bool activate(double sampleRate, uint32_t maxFrames);
		// [main] Deactivates the plugin; then the slot outputs silence. Gestures the plugin has open end.
		void deactivate();
		// [main] Whether activate() succeeded, until deactivate().
		bool active() const noexcept { return m_active; }
		// [main] Deactivates and destroys the plugin, e.g. a remote one's instance in its host process.
		void destroy();
		// [any] Whether the plugin is active for blocks of up to maxFrames at the sample rate.
		bool activeFor(double sampleRate, uint32_t maxFrames) const;
		// [any] Whether the plugin has failed: it fails its blocks, or a remote plugin's host process crashed, hung or
		// broke the protocol.
		bool failed() const noexcept;
		// [any] Whether the plugin itself is lost, not only a block that it answered too late: for what doesn't need
		// its audio, such as its editor.
		bool lost() const noexcept;
		// [any] Changes whenever the plugin's host instance is replaced, e.g. when it moves or is reloaded.
		uint64_t epoch() const noexcept;

		// [main] Loads a state the plugin saved, e.g. from a project file, before it is activated.
		bool loadState(const std::vector<uint8_t>& state, plugin::StateContext context = plugin::StateContext::Project);
		// [main] Takes back the last loadState or loadPreset: loads the state the plugin had before it, which holds the
		// values set that the plugin had then, so setParameters doesn't send these again.
		bool restoreState(const std::vector<uint8_t>& before);
		// [main] Saves the plugin's state with the context, e.g. for a preset file. For a preset or a duplicate, `own`
		// holds the own values of parameters that automation or modulation moves: the plugin gets them and keeps them
		// while it saves, so its state has them, and gets the values it had before back afterwards.
		bool saveState(
			std::vector<uint8_t>& data, plugin::StateContext context, const std::map<uint32_t, double>& own = {});
		// [main] Whether the plugin has a state to save.
		bool hasState() const;
		// [main] Loads one of the plugin's presets; the plugin reports changed parameters through its host.
		bool loadPreset(const plugin::PresetInfo& preset);

		// [command thread] The values for the plugin's parameters, by parameter id: from the next block on, those
		// that changed since the last call reach the plugin as parameter changes at the block's start, up to half a
		// block's events per block and the rest in the blocks after it. A parameter
		// without a value, or that has none any more, keeps what the plugin has, e.g. from its state (#3029). own: the
		// parameters that the plugin changed itself after their value was set, which it keeps until they are set again,
		// also to the same value. Values of parameters the plugin doesn't have are ignored. Returns whether the plugin
		// gets a value.
		bool setParameters(const std::map<uint32_t, double>& values, const std::set<uint32_t>& own = {});
		// [main] The values of setParameters that the plugin has, by parameter id, for whoever stores its state
		// instead of them.
		struct Delivered
		{
			double set = 0.0;
			// The value the plugin reports, if its state may lack it: no block ran since a flush handed it over, and a
			// VST3 plugin's processor, whose state it is, learns values in blocks only. The adapter gives it one before
			// it saves, which a plugin that can't be activated doesn't get.
			std::optional<double> reported;
		};
		// Those that still wait for a block are left out.
		std::map<uint32_t, Delivered> deliveredParameters() const;

		// [main] While the plugin is inactive, so that no block takes the values of setParameters to it: hands them
		// over with Params::flushParams, and reports what the plugin changed itself, e.g. in its editor. Does nothing
		// while the plugin is active, as its next block does both.
		void flushParameters();
		// [main] While the plugin is inactive: hands it these values, by parameter id, whatever setParameters gave it.
		// For a built-in plugin, which gets its values with the automation while it is active.
		void giveParameters(const std::map<uint32_t, double>& values);

		// [any] From the next block on, the slot outputs its input while the plugin keeps processing, crossfading over
		// that block. The input is delayed by the plugin's latency, which the slot keeps reporting, so bypassing
		// never shifts timing.
		void setBypass(bool bypass) noexcept { m_bypass.store(bypass, std::memory_order_relaxed); }
		bool bypassed() const noexcept { return m_bypass.load(std::memory_order_relaxed); }

		// How blocks are processed: from now on for Process::mode, and for the plugin's own setProcessMode() from the
		// next prepare on, which activates it again. Offline blocks get a longer deadline in a host process.
		void setProcessMode(plugin::ProcessMode mode) noexcept { m_mode.store(mode, std::memory_order_relaxed); }

		void process(const graph::ProcessContext& context) noexcept override;
		// [any] What processing the plugin costs, from the time the thread that processes its blocks spends on them.
		const PluginLoad& processingLoad() const noexcept { return m_load; }
		// [any] Starts the load's peak over.
		void resetPeakLoad() noexcept { m_load.reset(); }
		uint32_t latency() const override;
		// Changes as the plugin loads a state or a preset, gets values of setParameters, changes a parameter itself
		// that events gave a value, reports other values when it is asked again, or has another host instance.
		uint64_t settingsSerial() const noexcept override;

	protected:
		void prepare(double sampleRate, uint32_t maxFrames) override;

	private:
		struct Port
		{
			std::vector<float> samples; // channels × maxFrames
			std::vector<float*> channels;
		};

		void allocate(bool input, uint32_t maxFrames);
		// [any] Gives settingsSerial another number.
		void settingsChanged() noexcept;
		// [main] Loads a state or a preset into the plugin and captures the parameters it leaves, without what
		// modulators would send meanwhile (settingsSerial).
		// ponytail: a block on its way as the load begins may still bring one; wait for its end if that ever shows.
		bool load(const std::function<bool()>& action);
		// What the audio thread needs of the plugin's parameter list, by the plugin's parameter index. The list never
		// changes in a table: another list is another table (publishTable), and one whose ids stay keeps its table.
		struct ParameterTable
		{
			explicit ParameterTable(const std::vector<PluginParameter>& parameters);

			uint64_t serial = 0; // counts the published tables
			std::vector<uint32_t> ids;
			std::vector<std::pair<uint32_t, uint32_t>> index; // id → index in ids, sorted by id
			// Values from setParameters that the plugin doesn't have yet.
			std::unique_ptr<std::atomic<double>[]> targets;
			std::unique_ptr<std::atomic<bool>[]> changed;
			// While a preset or a duplicate of the plugin saves: the parameter's own value, which the audio thread
			// gives the plugin instead of automation's or modulation's, so the state it saves has it. NaN otherwise.
			std::unique_ptr<std::atomic<double>[]> held;
			// Audio thread: the last signal value it withheld from the plugin while the parameter was held. NaN if
			// none.
			std::unique_ptr<std::atomic<double>[]> withheld;
			// Held values still to send at the start of a block, and those that are. Main thread sets one and counts
			// it; the audio thread sends it and counts it down.
			std::unique_ptr<std::atomic<uint8_t>[]> heldPending;
			std::atomic<uint32_t> heldPendingCount{0};
			// Counts the times held values were set for delivery and the serial a block has processed: the main thread
			// waits until heldDelivered reaches the serial it set.
			std::atomic<uint64_t> heldSerial{0};
			std::atomic<uint64_t> heldDelivered{0};
			std::atomic<uint64_t> changes{0}; // counts the calls that marked a value as changed
			// The index of a parameter, or none.
			std::optional<uint32_t> indexOf(uint32_t id) const noexcept;
			// Audio thread: the calls whose values went out, the held serial it sent at a block's start, and the
			// gesture each parameter has open, or 0.
			uint64_t seenChanges = 0;
			uint64_t seenHeld = 0;
			std::vector<uint64_t> openGestures;
			// The value each parameter has as far as the slot knows: the last one that it got or that the plugin
			// reported. NaN until an event gives it one, and again after the plugin's values changed otherwise. Atomic:
			// the main thread compares a rescan's read value with the last one given.
			std::unique_ptr<std::atomic<double>[]> given;
			std::vector<int64_t> ownAt; // the steady time of the last value that the plugin reported as its own, or -1
		};

		enum class SideChainActivation : uint8_t
		{
			Default,
			Off,
			On
		};
		std::vector<plugin::AudioPortInfo> readPorts(bool input) const;
		void capturePorts();
		void activateOutputs();
		void activateSideChain();
		void activateSideChainWhileProcessing(SideChainActivation wanted) noexcept;
		// [main] Whether activateOutputs switched on the outputs that setOutputs wants now.
		bool outputsActivated() const;
		void addParameterChanges() noexcept;
		bool readParameters(std::vector<PluginParameter>& parameters) const;
		// [main] The values that the audio thread last gave parameters with events, by parameter; none for the others.
		std::map<uint32_t, double> givenValues() const;
		// [main] Reads the parameter's value again while no block runs, and says whether it isn't the one that the
		// plugin was last given, so the plugin's own change. nullopt if every read until then met a block, or the
		// plugin doesn't answer.
		std::optional<bool> readBetweenBlocks(
			PluginParameter& parameter, std::chrono::steady_clock::time_point until) const;
		void captureParameters();
		// [main] Under m_parameterDataMutex: whether the parameters have the current table's ids in its order.
		bool sameIds(const std::vector<PluginParameter>& parameters) const;
		// [main] Under m_parameterDataMutex: makes the table the current one, which the audio thread takes over at its
		// next block, and frees those it can't use any more.
		void publishTable(std::unique_ptr<ParameterTable> table);
		// [audio] Takes over the current table at a block's start, with the gestures open in the one before, and lets
		// go of that one. Gestures of parameters that the new table lacks end. Real-time safe. Also [main] while no
		// graph processes the slot.
		void adoptTable() noexcept;
		// [main] Under m_parameterDataMutex: frees the tables the audio thread let go of.
		void freeOldTables();
		// What playback had at a frame of the block: where it played, the cycle lap and the arranger turns, or
		// not playing.
		static TransportStamp stampAt(const graph::ProcessContext& context, uint32_t offset) noexcept;
		// Reports the plugin's own parameter changes and gestures for the document and the automation: those of a
		// block, or without a context those of a flush, which didn't play. Leaves out gestures of parameters the slot
		// doesn't know. Real-time safe.
		void reportParameterChanges(const graph::ProcessContext* context) noexcept;
		// Whether a value reported for the parameter with that index in the held table, in a block or flush that began
		// at blockStart, is one the plugin was given, not a change of its own. Real-time safe.
		bool repeatsGiven(const plugin::Event& event, uint32_t index, int64_t blockStart) const noexcept;
		// Queues a change for the engine. A gesture's end that doesn't fit waits for the next block, with every change
		// after it. Returns whether the change is on its way. Real-time safe.
		bool report(const ParameterChange& change) noexcept;
		// Ends the gestures open in the held table, as the plugin can't any more: it was deactivated, destroyed or
		// failed, its new parameter list lacks them, or it got another list while inactive. Without their end, touch
		// automation would go on recording. Real-time safe.
		void endGestures(const TransportStamp& stamp) noexcept;
		// Whether the plugin won't answer any more, as opposed to a single block its host process answered too late.
		bool gone() const noexcept;
		// The plugin's main output as the node's audio, and its notes unless bypassed.
		void output(const graph::ProcessContext& context, bool bypass) noexcept;
		void convertEvents(const graph::ProcessContext& context) noexcept;
		// For a block that plays without the plugin: notes whose note-off is in it end in the plugin's next block.
		void keepNoteOffs(const graph::EventBuffer& events) noexcept;
		// Adds the kept note-offs at the start of the block's events (m_eventsIn), and notes which notes sound after
		// the block, once it has all of them.
		void addKeptNoteOffs() noexcept;
		void followNotes() noexcept;

		const uint64_t m_slot;
		rt::MpmcQueue<ParameterChange>* const m_changeQueue;
		std::unique_ptr<plugin::Plugin> m_plugin;
		plugin::AudioPorts* m_ports = nullptr;
		plugin::Latency* m_latency = nullptr;
		bool m_active = false;
		std::atomic<double> m_activeRate{0.0}; // what it is active for
		std::atomic<uint32_t> m_activeFrames{0};
		std::atomic<bool> m_bypass{false};

		// Guards the parameter data up to m_published against capture, rescan and setParameters. The audio thread
		// takes no lock: it reads only the table it holds, m_heldTable.
		mutable std::mutex m_parameterDataMutex;
		std::vector<std::optional<double>> m_set; // what setParameters set last, by the plugin's parameter index
		std::vector<bool> m_own;                  // the same index: the plugin changed it itself since
		std::map<uint32_t, double> m_setBefore;   // what the plugin had of m_set before the last capture, by id
		// The published tables that the audio thread may still use, oldest first; the last is the current one. The
		// audio thread only ever moves on to newer tables, so those older than the one it holds are free to go.
		std::vector<std::unique_ptr<ParameterTable>> m_tables;
		std::atomic<ParameterTable*> m_published{nullptr}; // the current table, for the audio thread
		ParameterTable* m_heldTable = nullptr;             // audio thread: the table it uses
		std::atomic<uint64_t> m_heldSerial{0};             // its serial, so the main thread knows what it let go of
		std::atomic<bool> m_delivering{false}; // the audio thread took values that the plugin's block doesn't have yet
		std::set<uint32_t> m_flushed;          // main thread: the parameters flushed since the last block
		std::atomic<bool> m_processed{false};  // a block ran since the last flush, so m_flushed is over
		std::atomic<plugin::ProcessMode> m_mode{plugin::ProcessMode::Realtime};
		std::atomic<bool> m_failed{false};
		std::atomic<uint64_t> m_settings{0}; // see settingsSerial
		std::atomic<bool> m_reread{false};   // the plugin's values were read again: ParameterTable::given is outdated
		std::atomic<bool> m_loading{false};  // see load
		// Main thread: set while it flushes parameters to an active plugin or changes its held values, so a block that
		// finds it taken plays without the plugin instead of sharing its connection.
		std::atomic<bool> m_pluginBusy{false};
		// Audio thread: counted at the start and end of each block, so the main thread knows that blocks run.
		std::atomic<uint64_t> m_blocksStarted{0};
		std::atomic<uint64_t> m_blocksEnded{0};

		// Allocated in prepare, used by the audio thread.
		std::vector<Port> m_inputPorts;
		std::vector<Port> m_outputPorts;
		std::vector<plugin::AudioBuffer> m_inputs;
		std::vector<plugin::AudioBuffer> m_outputs;
		std::vector<int> m_inputSideChain; // per input port, its side-chain index or -1
		uint32_t m_mainInput = 0;
		uint32_t m_mainOutput = 0;
		bool m_hasMainInput = false;
		plugin::EventList m_eventsIn;
		plugin::EventList m_eventsOut;
		std::vector<plugin::TransportSegment> m_transport;
		bool m_started = false;
		bool m_played = false;         // the last block filled m_outputs
		bool m_dropping = false;       // the last block dropped events
		uint64_t m_sentHeldSerial = 0; // audio thread: the held serial this block sent at its start, or 0
		// Audio thread, or the main thread while no block runs, by channel × 128 + key: the notes the plugin got a
		// note-on and no note-off for, and those of them that have to end in its next block, as it didn't get their
		// note-off or was activated anew since. Without that a note would hang in a plugin that keeps its voices then
		// (#3168).
		using Notes = std::bitset<size_t{16} * 128>;
		Notes m_sounding;
		Notes m_keptNoteOffs;
		int64_t m_steadyTime = 0;
		PluginLoad m_load;
		// The input, delayed by the plugin's latency for bypass: a ring of g_maxAudioChannels × m_dryLength.
		std::vector<float> m_dry;
		size_t m_dryLength = 0; // latency + maxFrames
		size_t m_dryWrite = 0;
		uint32_t m_delay = 0;    // the plugin's latency when it was activated
		bool m_bypassed = false; // the last block's bypass
		uint32_t m_maxFrames = 0;
		// The plugin's parameters as the engine captured them when it made the plugin and after loadState; the capture
		// happens on the plugin's main thread, reading it on the command thread. Locked after m_parameterDataMutex.
		mutable std::mutex m_parameterMutex;
		std::vector<PluginParameter> m_parameters;
		std::vector<plugin::AudioPortInfo> m_outputInfos; // guarded by m_parameterMutex
		std::vector<plugin::AudioPortInfo> m_sideChainInfos;
		plugin::AudioPortsActivation* m_portActivation = nullptr;
		bool m_sideChainOnAudioThread = false;
		std::atomic<SideChainActivation> m_wantedSideChain{SideChainActivation::Default};
		// Changed only on the plugin main thread while inactive or on the audio thread while processing.
		// Empty when at least one port refused the last request.
		std::optional<SideChainActivation> m_appliedSideChain = SideChainActivation::Default;
		std::set<uint32_t> m_wantedOutputs; // the same; see setOutputs
		std::set<uint32_t> m_activeOutputs; // [main] the ones activateOutputs switched on
		// Guards m_plugin's lifetime against main-thread queries and destroy. Lock order: before the remote proxy's
		// m_callMutex; the proxy calls the engine's slot callbacks without holding its call lock.
		mutable std::mutex m_pluginMutex;
		uint64_t m_nextGesture = 0;                 // audio thread: the ids of the gestures reported
		std::vector<ParameterChange> m_waitingEnds; // ends the engine's queue had no room for, within its capacity
		TransportStamp m_lastStamp;                 // the last frame processed
		size_t m_droppedChanges = 0;
		bool m_droppingChanges = false; // the last block dropped parameter changes
	};

	// Plays a further output of an instrument's plugin on another channel (#73): the graph processes it after the node
	// that runs the slot.
	class PluginSlotOutput final : public graph::Processor
	{
	public:
		PluginSlotOutput(std::shared_ptr<const PluginSlot> slot, uint32_t port) : m_slot(std::move(slot)), m_port(port)
		{
		}

		void process(const graph::ProcessContext& context) noexcept override { m_slot->copyOutput(m_port, context); }

	private:
		std::shared_ptr<const PluginSlot> m_slot;
		uint32_t m_port;
	};
}
