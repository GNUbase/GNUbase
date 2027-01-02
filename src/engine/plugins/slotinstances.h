// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/rendersnapshot.h"
#include "engine/plugins/hostmenu.h"
#include "engine/plugins/pluginslot.h"
#include "engine/schema.h"
#include "plugin/extensions.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	struct ExternalEffectSetup;
	struct ExternalInstrumentSetup;
}

namespace gnubase::engine::plugins
{
	class HostManager;

	// Thrown by a remote factory for a plugin that couldn't be made because the engine doesn't know it, e.g. as the
	// plugin scan hasn't got to its file yet.
	class UnknownPlugin : public std::runtime_error
	{
	public:
		using std::runtime_error::runtime_error;
	};

	// The plugins of the project's slots (#282), for the audio engine's graphs. Making, activating, deactivating and
	// destroying a plugin are jobs on the plugin job thread (HostManager::run), never on the command or audio
	// thread: until its plugin is active for the device's sample rate and block size, a slot's node has no processor
	// and passes its audio on. A plugin that a graph may still process is deactivated only once the audio thread runs
	// a graph without it: a thread of its own waits for that, woken by wake, so the job thread stays free meanwhile.
	class SlotInstances
	{
		struct Instance;

	public:
		// A slot of the render snapshot, on a channel with that many audio channels.
		struct Wanted
		{
			const RenderSlot* slot = nullptr;
			uint32_t channels = 2;
			// An instrument track's instrument (#73) instead of an insert effect; a change makes a new instance.
			bool instrument = false;
			// For a slot with an external effect (#1867) that is set up: how it meets the device; a change makes a new
			// instance. Without it such a slot is unavailable.
			std::shared_ptr<const ExternalEffectSetup> external = nullptr;
			// The same for an instrument track whose instrument is an external instrument that is set up.
			std::shared_ptr<const ExternalInstrumentSetup> externalInstrument = nullptr;
		};

		// [plugin job thread] Makes the plugin with this id for that many audio channels, or returns none if there is
		// no such plugin.
		using Factory =
			std::function<std::unique_ptr<plugin::Plugin>(const std::string& plugin, uint32_t channels, plugin::Host&)>;

		// [plugin job thread] Makes a plugin for a plugin host process, such as an effect or instrument of a format
		// other than built-in (#73, #282), or returns none. May throw UnknownPlugin.
		using RemoteFactory =
			std::function<std::unique_ptr<plugin::Plugin>(const std::string& plugin, plugin::Host& host)>;

		// changed is called on any thread when a plugin became ready or failed, or asked to be restarted; the engine
		// then builds its graph again (update). retired(generation) tells whether the audio thread can no longer
		// process a graph older than that generation; it is asked again after each wake. Without a factory, slots get
		// the built-in plugins, and plugins of other formats the remote factory. Without remote either, plugins that
		// aren't built in are unavailable.
		// known tells whether a plugin can be made now that remote threw UnknownPlugin for: update makes it then.
		SlotInstances(HostManager& jobs, std::function<void()> changed,
			std::function<bool(uint64_t generation)> retired, Factory factory = {}, RemoteFactory remote = {},
			rt::MpmcQueue<ParameterChange>* changes = nullptr,
			std::function<bool(const std::string& plugin)> known = {},
			std::function<void(const plugin::PlaybackRequest&)> playback = {});
		// Destroys the plugins on the job thread and waits for it; no graph may process them any more.
		~SlotInstances();
		SlotInstances(const SlotInstances&) = delete;
		SlotInstances& operator=(const SlotInstances&) = delete;
		SlotInstances(SlotInstances&&) = delete;
		SlotInstances& operator=(SlotInstances&&) = delete;

		// [command thread] Replaces the factory for plugins made from now on, before any is made; none: the built-in
		// and remote defaults.
		void setFactory(Factory factory);

		// [command thread] Brings the plugins in line with the slots for a device at the sample rate and block size:
		// makes and activates new ones, passes on parameter values and bypass, and marks those that must leave the
		// graph before they are deactivated, reactivated or destroyed. Call retire once the graph without them is
		// published.
		void update(const std::vector<Wanted>& slots, double sampleRate, uint32_t maxFrames);
		// [command thread] The processor for a slot's node, or none while its plugin isn't ready.
		std::shared_ptr<PluginSlot> processor(uint64_t slot) const;
		// [command thread] Starts the peak load of every slot's plugin over, also of one that isn't in the graph now.
		void resetPeakLoads();
		// [command thread] The parameters the slot's plugin reported when it was made or it asked for a rescan, and
		// their values then; empty for no slot or while its plugin isn't made.
		std::vector<PluginParameter> pluginParameters(uint64_t slot) const;
		// [command thread] The slot plugin's audio output ports, or none for no slot or while its plugin isn't made.
		std::vector<plugin::AudioPortInfo> outputPorts(uint64_t slot) const;
		std::vector<plugin::AudioPortInfo> sideChainInputs(uint64_t slot) const;
		// [command thread] The slot plugin's remote control pages, or none for no slot or plugin, or a plugin without
		// the RemoteControls extension.
		std::vector<plugin::RemoteControlsPage> remoteControls(uint64_t slot) const;
		// [command thread] The names an instrument's plugin gave its keys (NoteNames) when it was made, last loaded a
		// preset or a state, asked for a parameter rescan or said they changed (HostNoteNames); empty for no slot, an
		// insert effect or a plugin that names none. Never asks the plugin.
		std::vector<plugin::NoteName> noteNames(uint64_t slot) const;
		// [command thread] The key switches of the preset the slot's plugin has loaded, asked now; none for no slot,
		// while it runs another plugin than this or none, or for a plugin without the KeySwitches extension.
		std::vector<plugin::KeySwitch> keySwitches(uint64_t slot, const std::string& plugin) const;
		// [command thread] The note expressions an instrument's plugin listed for its first note port and channel 0
		// when it was made, last loaded a preset or a state, or asked for a parameter rescan; empty for no slot, an
		// insert effect, another plugin than this or a plugin that lists none. Never asks the plugin.
		std::vector<plugin::NoteExpressionInfo> noteExpressions(uint64_t slot, const std::string& plugin) const;
		// [command thread] The note expressions of a note port and channel that the slot's plugin lists right now,
		// asked now; none for no slot, while it runs another plugin than this or none, or without the NoteExpressions
		// extension.
		std::vector<plugin::NoteExpressionInfo> liveNoteExpressions(
			uint64_t slot, const std::string& plugin, uint32_t port, uint32_t channel) const;
		// [command thread] The slots whose plugin asked for a parameter rescan since the last call, with the
		// HostParams::Rescan flags, and clears them.
		std::map<uint64_t, uint32_t> takeRescans();
		// [command thread] The slot plugin's own text for a parameter value, or the value a text names; nullopt for no
		// slot or plugin, no Params extension, or a plugin that doesn't convert it.
		ParameterText parameterValueToText(uint64_t slot, uint32_t parameter, double value) const;
		ParameterNumber parameterTextToValue(uint64_t slot, uint32_t parameter, std::string_view text) const;
		// What loading a preset or a state into a slot's plugin left its parameters at.
		struct PresetResult
		{
			bool ok = false;
			std::vector<PluginParameter> parameters;
			std::vector<uint8_t> state;
			std::vector<uint8_t> before; // the state before the load; empty if the plugin couldn't save it
		};
		// What saving a slot's plugin state returned.
		struct StateResult
		{
			bool ok = false;
			std::vector<uint8_t> data;
		};
		// What opening, closing or resizing a slot's plugin editor returned. changed says whether it opened or closed
		// an editor: an open editor asked to open again, or a closed one asked to close, is a no-op with changed false.
		// shown is false while the plugin hid its editor.
		struct EditorResult
		{
			bool ok = false;
			bool floating = false;
			uint32_t width = 0;
			uint32_t height = 0;
			bool canResize = false;
			bool shown = true;
			bool changed = false;
			std::string error;
			bool docked = false;                     // its frame covers the area it was opened with or docked to
			std::optional<plugin::EditorArea> frame; // its frame window's outer rectangle, when it has one
		};
		struct PendingEditor
		{
			uint64_t generation = 0;
			std::future<EditorResult> result;
		};
		// [command thread] Held by the job that waits for a load; while it lives, the slot's plugin instance's
		// parameter rescans wait, as the load's finish command brings the loaded parameters into the document. Copies
		// share one hold; release() lets the job release it once its finish command ran or failed, before job.finished.
		class LoadHold
		{
		public:
			LoadHold() = default;
			void release() noexcept
			{
				if (m_token)
					*m_token = nullptr;
			}

		private:
			friend class SlotInstances;
			explicit LoadHold(std::shared_ptr<void> token)
				: m_token(std::make_shared<std::shared_ptr<void>>(std::move(token)))
			{
			}
			std::shared_ptr<std::shared_ptr<void>> m_token;
		};
		// [command thread] Starts an action on the slot's current plugin instance on the plugin job thread; the job
		// gets only the instance handle and the action, never the slot table. generation identifies the instance for
		// the completion command: it changes when the slot gets another plugin instance.
		struct PendingLoad
		{
			uint64_t generation = 0;
			std::future<PresetResult> result;
			LoadHold hold;
		};
		PendingLoad load(uint64_t slot, std::function<bool(PluginSlot&)> action);
		// [command thread] The same, saving the slot's plugin state.
		struct PendingSave
		{
			uint64_t generation = 0;
			std::future<StateResult> result;
		};
		PendingSave saveState(uint64_t slot, plugin::StateContext context, const std::map<uint32_t, double>& own = {});

		// What a slot's plugin holds now, for what stores or copies the slot (#2937). It is newer than the slot's own
		// state once the plugin changed something by itself, such as a patch chosen in its editor.
		struct LiveState
		{
			using State = std::shared_ptr<const std::vector<uint8_t>>;

			std::string plugin;
			State base;  // the slot's state when the plugin's was saved
			State state; // the plugin's
			// The values set for the slot that the plugin had then.
			std::map<uint32_t, PluginSlot::Delivered> parameters;
			// The static values of the parameters that automation lanes play, which the state can't hold: it has what
			// the lane played last. Whoever stores the state knows the lanes and fills this in.
			// NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers wants it
			std::map<uint32_t, double> automated = {};

			// Gives a copy of the slot the plugin's state, unless the slot got another plugin or state since. The set
			// values that the state holds go: the plugin may have changed them since, and they would win over it. One
			// that it may lack becomes what the plugin reports. The automated ones stay.
			void store(
				const std::string& slotPlugin, State& slotState, std::map<uint32_t, double>& slotParameters) const;
		};
		using LiveStates = std::map<uint64_t, LiveState>; // by slot

		// The states that saveStates is fetching.
		class PendingStates
		{
		public:
			// [any thread] False if the plugins haven't all saved theirs after the timeout.
			bool wait(std::chrono::milliseconds timeout) const;
			// [command thread] The same, for as long as a command waits (plugin::remote::Deadlines::states).
			bool wait() const { return wait(m_patience); }
			// [any thread] The states so far. A plugin that failed, can't save or hasn't yet has the one it saved
			// last, if any. Once wait returned true they stay the same, whatever the plugins save later for others.
			// outdated gets the slots whose plugin runs but hasn't saved its state, as it wasn't its turn yet or saving
			// failed: what it changed since may be missing.
			LiveStates get(std::vector<uint64_t>* outdated = nullptr) const;

		private:
			friend class SlotInstances;
			// Shared with the job.
			struct Saves
			{
				std::mutex mutex;
				std::set<uint64_t> waiting; // the slots whose plugin still has to save
				// Of the slots whose turn is over; none for a plugin that never saved one.
				std::map<uint64_t, std::optional<LiveState>> states;
			};
			std::shared_future<void> m_saved; // not valid with no plugin to ask
			std::chrono::milliseconds m_patience{0};
			std::shared_ptr<Saves> m_saves = std::make_shared<Saves>();
			std::vector<std::shared_ptr<Instance>> m_instances;
		};
		// [command thread] Starts saving the states of the hosted plugins of these slots, or of all, on the plugin job
		// thread. The built-in plugins are left out: the slot's parameter values are all they have.
		PendingStates saveStates(const std::optional<std::vector<uint64_t>>& slots = std::nullopt) const;
		// [command thread] Whether a plugin marked its state as changed (HostState) since the last call.
		bool takeStateDirty();
		// A picture of a slot's plugin editor, or why there is none.
		struct EditorCapture
		{
			plugin::EditorImage image;
			std::string error; // empty with an image
		};
		// [command thread] Starts taking it on the plugin job thread.
		std::future<EditorCapture> captureEditor(uint64_t slot) const;
		// [command thread] Gives the slot's plugin the project's musical context on the plugin job thread.
		void setMusicalContent(uint64_t slot, plugin::MusicalContent content);
		// [command thread] Starts opening, closing, showing, hiding or resizing the slot's plugin editor on the plugin
		// job thread.
		// With an area, a new editor opens docked over it (plugin::GuiDock) if it can.
		PendingEditor openEditor(uint64_t slot, bool floating, double scale,
			const std::optional<plugin::EditorArea>& area = std::nullopt, bool allowWindowResize = false);
		// [command thread] Starts docking the slot's open editor over an area, or without one making it a window of
		// its own again, on the plugin job thread. Nothing happens if it can't.
		void dockEditor(uint64_t slot, const std::optional<plugin::EditorArea>& area);
		// [command thread] Starts giving the open editors of the slots with this plugin another scale on the plugin job
		// thread. An editor that takes none stays as it is; the frame of the others follows their new size.
		void setEditorScale(const std::string& plugin, double scale);
		PendingEditor closeEditor(uint64_t slot);
		PendingEditor setEditorShown(uint64_t slot, bool shown);
		PendingEditor resizeEditor(uint64_t slot, uint32_t width, uint32_t height);

		// An editor change the plugin asked its host for (HostGui) or that the engine found (removal, failure,
		// replacement): resized, shown, hidden or closed, a key it didn't handle, where its frame is, or a press in
		// it. Width and height are set for Resized only, the key fields for Key only.
		struct EditorEvent
		{
			enum class Kind : uint8_t
			{
				Resized,
				Shown,
				Hidden,
				Closed,
				Key,
				Frame,
				Pressed,
			};

			Kind kind = Kind::Closed;
			uint64_t slot = 0;
			uint32_t width = 0;
			uint32_t height = 0;
			uint32_t scancode = 0; // the key of a Key event: as plugin::KeyEvent has it
			uint32_t character = 0;
			uint32_t modifiers = 0;
			bool down = true;
			bool repeat = false;
			int32_t x = 0; // the frame window's outer rectangle of a Frame event, in desktop pixels
			int32_t y = 0;
		};

		// [command thread] Closes the editors of slots whose plugin failed or changed host instance since it opened,
		// and returns the editor changes since the last call, also those of slots removed or replaced by update.
		std::vector<EditorEvent> takeEditorEvents();

		// The engine's own answers for a plugin's menu (HostContextMenu, HostMenuPopup): what the menu needs of the
		// project, given on the command thread, while a plugin asks on its own thread.
		void setHostMenuData(std::shared_ptr<const hostmenu::Snapshot> snapshot);
		void setHostMenuAction(std::function<void(uint64_t slot, uint32_t parameter, uint32_t action)> action);
		// A menu event for the engine to announce on the command thread: a popup that opened, or one that closed.
		struct HostMenuEvent
		{
			bool open = false;
			uint64_t slot = 0;
			uint32_t popup = 0;
			Json data; // the event's data, as plugin.hostMenu or plugin.hostMenuClosed emits it
			std::vector<uint32_t> pluginActions; // an open popup's enabled plugin entries
			bool pluginPopup = false;            // opened with HostMenuPopup::popUpHostMenu, which hears when it closes
		};
		// [command thread] The events since the last call, including closing popups whose plugin failed, changed
		// instance or lost its editor since.
		std::vector<HostMenuEvent> takeHostMenuEvents();
		// [command thread] Reports to the plugin that its popup closed, chosen with that plugin action or not.
		void hostMenuClosed(uint64_t slot, uint32_t popup, bool chosen, uint32_t action);
		// [command thread] The slots whose plugin editor is open.
		std::set<uint64_t> openEditors() const;
		// [command thread] Whether update would make a plugin that wasn't known when its slot first wanted it.
		bool anyFound() const;
		// [command thread] Whether a slot's plugin wasn't known when the slot first wanted it, found since or not.
		bool anyUnknown() const;
		// Why a slot's plugin failed (status).
		struct Problem
		{
			bool unknown = false; // the engine didn't know the plugin
			bool found = false;   // it knows it now: the next update makes it
			std::string error;    // what making or activating it threw; empty if the plugin only refused
		};
		// [command thread]
		Problem problem(uint64_t slot) const;
		// [command thread] Identifies the slot's current plugin instance, or 0 without one; it changes whenever the
		// slot's plugin instance is made again.
		uint64_t slotGeneration(uint64_t slot) const;
		// [command thread] A state the slot's plugin was just loaded with, which the slot's instance keeps so that the
		// next graph build doesn't make the plugin again.
		void adoptState(uint64_t slot, std::shared_ptr<const std::vector<uint8_t>> state);
		// [command thread] Gives the slot's plugin the state back that it had before the last load, on the plugin job
		// thread, and reports its values as a rescan does: the document takes them as the plugin's own.
		void restoreState(uint64_t slot, std::shared_ptr<const std::vector<uint8_t>> before);
		// [any thread] Lists a plugin's presets on the plugin job thread, making a temporary instance for it. Cached
		// per plugin by the caller, so it runs once per plugin, not per slot instance.
		std::future<std::vector<plugin::PresetInfo>> discoverPresets(const std::string& plugin);
		// [command thread] "loading", "active", "inactive", "failed" (it couldn't be made or activated) or
		// "unavailable" (this build has no such plugin); "" for no slot.
		std::string status(uint64_t slot) const;
		// [command thread] The slots whose plugin has failed (PluginSlot::failed): it fails its blocks, or its host
		// process crashed or hung, so that the slot outputs silence. A private render checks it after each block, to
		// fail instead of writing the silence. A bypassed slot is left out: it passes its input on, so it leaves no
		// gap.
		std::vector<uint64_t> failedSlots() const;
		// [command thread] Whether the slot has a plugin that is lost (PluginSlot::lost), such as after a crash.
		bool lost(uint64_t slot) const;
		// [command thread] How the slots' plugins process their blocks from the next block on, e.g. offline for an
		// export, so that a host process gives them the offline deadline (PluginSlot::setProcessMode). Plugins made
		// later are activated in that mode.
		void setProcessMode(plugin::ProcessMode mode) const;
		// [command thread] The graph of this generation, now published, has none of the plugins update marked: they
		// are deactivated, activated again or destroyed as soon as the audio thread runs it.
		void retire(uint64_t generation);
		// [command thread] Turns a slot's plugin's low-latency mode (plugin::LowLatency) on or off, for latency
		// constraining (#119): the plugin leaves the graph, is deactivated, switched and activated again on the job
		// thread, so that its latency is read anew, and the graph is built again after. A plugin that refuses stays in
		// the mode it is in and is not asked again until the other mode was wanted in between. Does nothing while the
		// plugin is leaving or a job is on it, or if it is in that mode.
		void setLowLatency(uint64_t slot, bool enabled);
		// [command thread] Whether the slot's plugin is in its low-latency mode, which latency constraining switched it
		// to, and whether its plugin has the mode at all (plugin::LowLatency); both false for no slot or while its
		// plugin isn't made.
		bool lowLatency(uint64_t slot) const;
		bool hasLowLatency(uint64_t slot) const;
		// [command thread] Whether the slot's plugin, now in the graph (processor), refused the low-latency mode that
		// setLowLatency last asked it for: constraining turns it off like one without the mode.
		bool refusedLowLatency(uint64_t slot) const;
		// [any thread, real-time safe] The audio thread started another graph, or the device stopped: plugins waiting
		// to leave a graph check retired again. Never blocks.
		void wake() const noexcept;

	private:
		struct Shared;
		class EngineHost;

		void start(const std::shared_ptr<Instance>& instance, const Wanted& wanted);
		void post(std::function<void()> job);
		// [any thread, not real-time] Queues PluginSlot::flushParameters for the instance's plugin.
		static void postFlush(Shared& shared, const std::shared_ptr<Instance>& instance);
		// [retirer thread] Queues the work of each retirement as a job once the audio thread can't process a graph
		// older than its generation any more, or the slots close, and sleeps until the next wake in between.
		static void retireWhenDue(Shared& shared);

		std::shared_ptr<Shared> m_shared;
		std::map<uint64_t, std::shared_ptr<Instance>> m_instances;
		std::vector<std::shared_ptr<Instance>> m_leaving; // to retire: they leave or change
		std::vector<uint64_t> m_closedEditors;            // slots whose editors closed, until takeEditorEvents
		uint64_t m_nextGeneration = 0;
		double m_sampleRate = 0.0;
		uint32_t m_maxFrames = 0;
		std::thread m_retirer; // last: it uses m_shared
	};
}
