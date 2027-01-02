// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/plugins/slotinstances.h"
#include "engine/audio/externaleffects.h"
#include "engine/audio/externalinstruments.h"

#include "engine/plugins/hostmanager.h"
#include "engine/processors/builtinplugin.h"
#include "platform/log.h"
#include "platform/rt/realtime.h"
#include "platform/rt/workerpool.h"

#include <algorithm>
#include <exception>
#include <future>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <utility>

namespace gnubase::engine::plugins
{
	namespace
	{
		enum class Action : uint8_t
		{
			Deactivate,
			Reactivate,
			LowLatency, // switches the plugin's low-latency mode to Instance::askedLowLatency and activates it again
			Destroy,
		};
	}

	namespace
	{
		struct Made
		{
			std::shared_ptr<PluginSlot> processor;
			std::string status;
		};

		void recordClosed(std::vector<uint64_t>& closed, uint64_t slot)
		{
			if (std::find(closed.begin(), closed.end(), slot) == closed.end())
				closed.push_back(slot);
		}

		// The values set for a slot's parameters that its plugin gets through PluginSlot::setParameters. A built-in
		// plugin has an automation lane for every parameter, which sends the values set as its static values
		// (channelAutomation), so they take that one way, in step with its automation.
		const std::map<uint32_t, double>& setParameters(const RenderSlot& slot)
		{
			static const std::map<uint32_t, double> none;
			return processors::findBuiltinPlugin(slot.plugin) != nullptr ? none : slot.parameters;
		}

		// The parameters whose set value the plugin changed itself since.
		std::set<uint32_t> ownParameters(const RenderSlot& slot)
		{
			std::set<uint32_t> own;
			for (const RenderPluginParameter& parameter : slot.parameterInfos)
				if (parameter.fromPlugin && slot.parameters.count(parameter.id) != 0)
					own.insert(parameter.id);
			return own;
		}

		// What a slot's new plugin gets on top of its state: the values set, or what the plugin made of them since.
		std::map<uint32_t, double> startParameters(const RenderSlot& slot)
		{
			std::map<uint32_t, double> values = setParameters(slot);
			for (const RenderPluginParameter& parameter : slot.parameterInfos)
				if (const auto set = values.find(parameter.id); set != values.end() && parameter.fromPlugin)
					set->second = parameter.value;
			return values;
		}

		// The values of a built-in plugin whose slot is off, and which so gets none from the automation; else none.
		std::map<uint32_t, double> inactiveParameters(const RenderSlot& slot)
		{
			std::map<uint32_t, double> values;
			if (const processors::BuiltinInfo* info =
					slot.active ? nullptr : processors::findBuiltinPlugin(slot.plugin))
				for (const processors::ParameterInfo& parameter : info->parameters)
					values[parameter.id] =
						processors::BuiltinPlugin::staticValue(parameter, slot.parameters, slot.state.get());
			return values;
		}

		// The built-in audio plugins only: the factory also makes the MIDI effects, which have no audio output and
		// belong in the MIDI slots, so a slot that names one (e.g. from a project file) is unavailable.
		std::unique_ptr<plugin::Plugin> makeBuiltin(const std::string& plugin, uint32_t channels, plugin::Host& host)
		{
			if (processors::findBuiltinPlugin(plugin) == nullptr)
				return nullptr;
			return processors::BuiltinFactory(channels).create(plugin, host);
		}

		template <typename Setup> bool sameSetup(const Setup* one, const Setup* other)
		{
			return one == other || (one != nullptr && other != nullptr && *one == *other);
		}

		// The window systems an editor can open on, the best first. owner is GNUbase's window on Wayland
		// (HostManager::setEditorOwner), without which GNUbase runs on X11: only a window there can stay in front of
		// it.
		std::vector<plugin::WindowApi> editorWindowApis([[maybe_unused]] const std::string& owner)
		{
#ifdef _WIN32
			return {plugin::WindowApi::Win32};
#elif defined(__APPLE__)
			return {plugin::WindowApi::Cocoa};
#else
			if (!owner.empty())
				return {plugin::WindowApi::Wayland, plugin::WindowApi::X11};
			return {plugin::WindowApi::X11};
#endif
		}

		// Creates a plugin's editor on a window system and shows it; destroys it again if that fails.
		SlotInstances::EditorResult openEditorOn(plugin::WindowApi api, plugin::Plugin& plugin, plugin::Gui& gui,
			bool floating, double scale, const std::optional<plugin::EditorArea>& area, bool allowWindowResize,
			const std::string& owner)
		{
			SlotInstances::EditorResult result;
			auto* frame = plugin::extension<plugin::GuiFrame>(plugin);
			if (frame != nullptr)
				static_cast<void>(frame->guiSetAllowWindowResize(allowWindowResize));
			if (!gui.guiCreate(api, floating))
			{
				result.error = "the plugin cannot open its editor";
				return result;
			}
			if (api == plugin::WindowApi::Wayland)
				static_cast<void>(gui.guiSetTransient({api, 0, owner}));
			static_cast<void>(gui.guiSetScale(scale));
			auto* dock = plugin::extension<plugin::GuiDock>(plugin);
			result.docked = area && dock != nullptr && dock->guiDock(&*area);
			if (!gui.guiShow())
				result.error = "the plugin cannot show its editor";
			else if (!gui.guiSize(result.width, result.height))
				result.error = "the plugin's editor has no size";
			if (!result.error.empty())
			{
				gui.guiDestroy();
				return result;
			}
			result.ok = true;
			result.floating = floating;
			result.canResize = gui.guiCanResize();
			result.shown = true;
			result.changed = true;
			plugin::EditorArea bounds;
			if (frame != nullptr && !floating && !result.docked && frame->guiFrameBounds(bounds))
				result.frame = bounds;
			return result;
		}

		// A temporary plugin's host while its presets are listed: it asks nothing of the engine.
		class DiscoverHost final : public plugin::Host
		{
		public:
			void requestRestart() override {}
			void requestProcess() override {}
			void requestCallback() override {}
			void* extension(std::string_view /*id*/) override { return nullptr; }
		};

		struct Created
		{
			std::unique_ptr<plugin::Plugin> plugin; // initialized
			bool failed = false;                    // there is one, but it doesn't initialize
		};

		Created initialized(std::unique_ptr<plugin::Plugin> plugin)
		{
			if (!plugin || plugin->init())
				return {std::move(plugin), false};
			return {nullptr, true};
		}

		// [plugin job thread] Creates and initializes a plugin. An id that isn't built in falls back, without a
		// factory of its own, to the remote factory, which runs it in a plugin host process (#73, #282). Built-in ids
		// stay local, so an audio slot that names a built-in MIDI effect stays unavailable instead of being sent to a
		// host process.
		Created create(const SlotInstances::Factory& factory, const SlotInstances::RemoteFactory& remote,
			const std::string& id, uint32_t channels, plugin::Host& host)
		{
			std::unique_ptr<plugin::Plugin> plugin =
				factory ? factory(id, channels, host) : makeBuiltin(id, channels, host);
			if (!plugin && !factory && remote && id.rfind("builtin:", 0) != 0)
				return {remote(id, host), false}; // HostManager::loadHere has initialized it
			return initialized(std::move(plugin));
		}

		// [plugin job thread] Makes a slot's plugin and activates it if the slot wants it active.
		Made make(const SlotInstances::Factory& factory, const SlotInstances::RemoteFactory& remote, plugin::Host& host,
			const RenderSlot& wanted, uint32_t channels, double sampleRate, uint32_t maxFrames,
			plugin::ProcessMode mode, rt::MpmcQueue<ParameterChange>* changes, const ExternalEffectSetup* external,
			const ExternalInstrumentSetup* externalInstrument)
		{
			Created created;
			if (const std::optional<std::string> effect = externalEffectName(wanted.plugin); effect)
			{
				if (external != nullptr)
					created = initialized(std::make_unique<ExternalEffect>(*effect, *external, channels));
			}
			else if (const std::optional<std::string> name = externalInstrumentName(wanted.plugin); name)
			{
				if (externalInstrument != nullptr)
					created = initialized(std::make_unique<ExternalInstrument>(*name, *externalInstrument, channels));
			}
			else
			{
				created = create(factory, remote, wanted.plugin, channels, host);
			}
			if (created.failed)
			{
				logging::warning("Plugin slot {}: {} doesn't initialize", wanted.id, wanted.plugin);
				return {nullptr, "failed"};
			}
			if (!created.plugin)
				return {nullptr, "unavailable"};
			auto processor = std::make_shared<PluginSlot>(std::move(created.plugin), wanted.id, changes);
			if (wanted.state && !processor->loadState(*wanted.state))
				logging::warning("Plugin slot {}: {} doesn't take its saved state", wanted.id, wanted.plugin);
			processor->setParameters(startParameters(wanted));
			processor->setBypass(wanted.bypass);
			processor->setOutputs(wanted.outputs);
			processor->setSideChainEnabled(wanted.sideChainEnabled);
			processor->setProcessMode(mode); // which activate passes on to the plugin
			if (!wanted.active)
			{
				processor->flushParameters();
				return {std::move(processor), "inactive"};
			}
			const bool active = sampleRate > 0.0 && processor->activate(sampleRate, maxFrames);
			return {std::move(processor), active ? "active" : "failed"};
		}
	}

	struct SlotInstances::Shared
	{
		HostManager& jobs;
		std::function<void()> changed;
		std::function<bool(uint64_t)> retired;
		mutable std::mutex factoryMutex; // guards factory: set on the command thread, read by job threads
		Factory factory;
		RemoteFactory remote;
		std::function<bool(const std::string& plugin)> known;
		std::function<void(const plugin::PlaybackRequest&)> playback;
		rt::MpmcQueue<ParameterChange>* changes = nullptr; // where the plugins report their parameter changes
		std::atomic<bool> closing{false};
		std::atomic<plugin::ProcessMode> mode{plugin::ProcessMode::Realtime}; // for the plugins made from now on
		std::mutex editorEventsMutex; // guards editorEvents, which plugin threads add to and the command thread takes
		std::vector<EditorEvent> editorEvents;
		mutable std::mutex hostMenuMutex; // guards the menu snapshot and the action that plugin threads post
		std::shared_ptr<const hostmenu::Snapshot> hostMenuData;
		std::function<void(uint64_t slot, uint32_t parameter, uint32_t action)> hostMenuAction;
		std::mutex
			hostMenuEventsMutex; // guards hostMenuEvents, which plugin threads add to and the command thread takes
		std::vector<HostMenuEvent> hostMenuEvents;

		// [any thread] Adds an editor change to be announced by the next command's events.
		void recordEditorEvent(EditorEvent event)
		{
			const std::scoped_lock lock(editorEventsMutex);
			editorEvents.push_back(event);
		}
		// [any thread] Adds a menu event to be announced by the next command's events.
		void recordHostMenuEvent(HostMenuEvent event)
		{
			const std::scoped_lock lock(hostMenuEventsMutex);
			hostMenuEvents.push_back(std::move(event));
		}

		// What retire leaves to the retirer thread, by generation, oldest first.
		struct Retirement
		{
			uint64_t generation = 0;
			std::function<void()> work;
		};
		std::mutex retireMutex;
		std::vector<Retirement> retirements;
		rt::Semaphore wakes; // released by wake and by retire, so the retirer thread checks the retirements again

		Shared(HostManager& manager, std::function<void()> onChange, std::function<bool(uint64_t)> isRetired,
			Factory make, RemoteFactory remotePlugin, rt::MpmcQueue<ParameterChange>* changeQueue,
			std::function<bool(const std::string&)> isKnown,
			std::function<void(const plugin::PlaybackRequest&)> onPlayback)
			: jobs(manager), changed(std::move(onChange)), retired(std::move(isRetired)), factory(std::move(make)),
			  remote(std::move(remotePlugin)), known(std::move(isKnown)), playback(std::move(onPlayback)),
			  changes(changeQueue)
		{
		}

		// The factory and the remote factory, as the command thread left them.
		std::pair<Factory, RemoteFactory> factories() const
		{
			const std::scoped_lock lock(factoryMutex);
			return {factory, remote};
		}
	};

	struct SlotInstances::Instance
	{
		uint64_t slot = 0;
		std::string plugin;
		uint32_t channels = 2;
		bool instrument = false; // an instrument track's instrument (#73), not an insert effect
		std::shared_ptr<const std::vector<uint8_t>> state; // what it was made with
		std::shared_ptr<const ExternalEffectSetup> external;
		std::shared_ptr<const ExternalInstrumentSetup> externalInstrument;
		std::shared_ptr<std::atomic<bool>> restart = std::make_shared<std::atomic<bool>>(false);
		std::shared_ptr<EngineHost> host; // the plugin's, outlives it
		std::atomic<uint32_t> rescans{0}; // HostParams::Rescan flags not yet posted to the document
		// Preset and state loads whose job hasn't released its hold yet: their rescans wait, as the finish command
		// brings the loaded parameters into the document.
		std::atomic<uint32_t> pendingLoads{0};
		std::atomic<bool> dirty{false};      // the plugin marked its state as changed, for takeStateDirty
		std::atomic<bool> flushing{false};   // a job that flushes the inactive plugin's parameters waits (postFlush)
		std::atomic<bool> lowLatency{false}; // the plugin is in its low-latency mode

		// Set by jobs, read by the command thread.
		mutable std::mutex mutex;
		std::shared_ptr<PluginSlot> processor;
		std::string status = "loading";
		bool unknown = false;                                    // it failed as the engine didn't know the plugin
		std::string failedWith;                                  // the error it failed with, for problem
		std::vector<plugin::NoteName> noteNames;                 // an instrument's, as readNoteNames last read them
		std::vector<plugin::NoteExpressionInfo> noteExpressions; // its own, as readNoteExpressions last read them
		std::optional<EditorResult> editor; // the open editor, while the slot's current plugin hosts it
		uint64_t editorEpoch = 0;           // the plugin's host instance epoch when the editor opened
		bool guiOpen = false;               // the plugin's Gui editor was created and not destroyed yet
		uint32_t nextMenuPopup = 1;         // the last id of a menu popup that the plugin asked for
		uint32_t menuPopup = 0;             // its open popup, 0 if none
		uint32_t menuParameter = plugin::g_noParam;
		uint64_t menuEpoch = 0;            // the plugin's host instance epoch when the popup opened
		bool menuHadEditor = false;        // the editor was open when the popup opened
		std::vector<uint32_t> menuActions; // the enabled entries of the plugin's own in the popup
		std::optional<LiveState> live;     // what the plugin saved last for saveStates

		// Command thread.
		uint64_t generation = 0;
		bool inGraph = false;
		bool leaving = false;            // waits for retire
		Action action = Action::Destroy; // what retire does with it
		// The low-latency mode the plugin was last asked for. It differs from lowLatency while the job that switches it
		// waits, which reads it, and after the plugin refused.
		bool askedLowLatency = false;
		double triedRate = 0.0; // what it was last activated for: a plugin that failed isn't tried again
		uint32_t triedFrames = 0;
		std::map<uint32_t, double> inactive; // inactiveParameters, for the jobs that save its state

		void set(Made made)
		{
			const std::scoped_lock lock(mutex);
			processor = std::move(made.processor);
			status = std::move(made.status);
			failedWith.clear();
		}
		void setStatus(std::string value)
		{
			const std::scoped_lock lock(mutex);
			status = std::move(value);
		}
		// [command thread] Whether the engine knows the plugin now that it didn't know when the instance was made.
		bool found(const std::function<bool(const std::string&)>& known) const
		{
			{
				const std::scoped_lock lock(mutex);
				if (!unknown)
					return false;
			}
			return known && known(plugin);
		}
		std::shared_ptr<PluginSlot> currentProcessor() const
		{
			const std::scoped_lock lock(mutex);
			return processor;
		}
		// [plugin job thread] Reads the names an instrument's plugin gives its keys; whether they changed.
		bool readNoteNames()
		{
			const std::shared_ptr<PluginSlot> current = instrument ? currentProcessor() : nullptr;
			if (!current)
				return false;
			std::vector<plugin::NoteName> read = current->noteNames();
			const std::scoped_lock lock(mutex);
			if (std::equal(read.begin(), read.end(), noteNames.begin(), noteNames.end(),
					[](const plugin::NoteName& a, const plugin::NoteName& b)
					{ return a.key == b.key && a.name == b.name; }))
				return false;
			noteNames = std::move(read);
			return true;
		}
		// [plugin job thread] Reads the note expressions an instrument's plugin lists for its first note port and
		// channel 0; whether they changed.
		bool readNoteExpressions()
		{
			const std::shared_ptr<PluginSlot> current = instrument ? currentProcessor() : nullptr;
			if (!current)
				return false;
			std::vector<plugin::NoteExpressionInfo> read = current->noteExpressions(0, 0);
			const std::scoped_lock lock(mutex);
			if (std::equal(read.begin(), read.end(), noteExpressions.begin(), noteExpressions.end(),
					[](const plugin::NoteExpressionInfo& a, const plugin::NoteExpressionInfo& b)
					{
						return a.id == b.id && a.name == b.name && a.shortName == b.shortName && a.unit == b.unit &&
							a.minValue == b.minValue && a.maxValue == b.maxValue && a.defaultValue == b.defaultValue &&
							a.stepCount == b.stepCount && a.flags == b.flags;
					}))
				return false;
			noteExpressions = std::move(read);
			return true;
		}
		// [plugin job thread] Saves the plugin's state into live; base is the slot's. A plugin that can't keeps live.
		// Returns false if the plugin runs and has a state but didn't save it.
		bool saveLive(const LiveState::State& base)
		{
			const std::shared_ptr<PluginSlot> current = currentProcessor();
			if (!current || current->failed() || !current->hasState())
				return true;
			try
			{
				std::map<uint32_t, PluginSlot::Delivered> delivered =
					current->deliveredParameters(); // before the state, which has them
				std::vector<uint8_t> data;
				if (!current->saveState(data, plugin::StateContext::Project))
					return current->failed(); // meanwhile, such as a crash
				if (data.empty())
					return true;
				// The same as last time stays the same buffer: every render of a command keeps the states it asked for
				// until the last one is done, and they can be megabytes (#3055). SlotInstances::update makes a plugin
				// again when its slot's state is another buffer, so code that puts a saved state back into the same
				// slot must copy it to force a new instance.
				const std::optional<LiveState> last = savedLast();
				LiveState::State blob = last && last->state && *last->state == data
					? last->state
					: std::make_shared<const std::vector<uint8_t>>(std::move(data));
				LiveState saved{plugin, base, std::move(blob), std::move(delivered)};
				const std::scoped_lock lock(mutex);
				live = std::move(saved);
				return true;
			}
			catch (const std::exception& error)
			{
				logging::warning("Plugin slot {}: {} doesn't save its state: {}", slot, plugin, error.what());
				return current->failed();
			}
		}
		std::optional<LiveState> savedLast() const
		{
			const std::scoped_lock lock(mutex);
			return live;
		}
		bool clearEditor()
		{
			const std::scoped_lock lock(mutex);
			if (!editor)
				return false;
			editor.reset();
			return true;
		}
		// [plugin job thread] Hides and destroys the GUI if it is still open, e.g. before the plugin is destroyed.
		void closeGui()
		{
			bool open = false;
			{
				const std::scoped_lock lock(mutex);
				open = guiOpen;
				guiOpen = false;
			}
			if (!open)
				return;
			const std::shared_ptr<PluginSlot> current = currentProcessor();
			if (!current || current->lost())
				return;
			if (auto* gui = plugin::extension<plugin::Gui>(current->plugin()))
			{
				static_cast<void>(gui->guiHide());
				gui->guiDestroy();
			}
		}
		// [plugin job thread] Does what retire marked it for.
		void apply(Action what, double sampleRate, uint32_t maxFrames)
		{
			const std::shared_ptr<PluginSlot> current = currentProcessor();
			if (!current)
				return;
			try
			{
				switch (what)
				{
				case Action::Destroy:
					closeGui();
					current->destroy();
					set({nullptr, "unavailable"});
					break;
				case Action::Deactivate:
					current->deactivate();
					current->flushParameters();
					set({current, "inactive"});
					break;
				case Action::Reactivate:
					if (current->active() || sampleRate <= 0.0) // else its reload may have activated it already
						current->deactivate();
					set({current, sampleRate > 0.0 && current->activate(sampleRate, maxFrames) ? "active" : "failed"});
					break;
				case Action::LowLatency:
					current->deactivate();
					if (auto* low = plugin::extension<plugin::LowLatency>(current->plugin());
						low != nullptr && low->setLowLatency(askedLowLatency))
						lowLatency = askedLowLatency;
					else
						logging::warning("Plugin slot {}: {} doesn't turn its low-latency mode {}", slot, plugin,
							askedLowLatency ? "on" : "off");
					set({current, sampleRate > 0.0 && current->activate(sampleRate, maxFrames) ? "active" : "failed"});
					break;
				}
			}
			catch (const std::exception& error)
			{
				logging::warning("Plugin slot: changing its plugin failed: {}", error.what());
				set({current, "failed"});
				const std::scoped_lock lock(mutex);
				failedWith = error.what();
			}
		}
	};

	void SlotInstances::postFlush(Shared& shared, const std::shared_ptr<Instance>& instance)
	{
		if (instance->flushing.exchange(true, std::memory_order_acq_rel))
			return; // the job that waits does it
		static_cast<void>(shared.jobs.run(
			[instance]
			{
				instance->flushing.store(false, std::memory_order_release);
				if (const std::shared_ptr<PluginSlot> processor = instance->currentProcessor())
					processor->flushParameters();
			}));
	}

	// What a slot's plugin asks of the engine. A restart takes the plugin out of the graph, deactivates it and
	// activates it again. A parameter rescan re-reads the slot's parameters on the plugin's main thread and posts them
	// to the document through audio.updatePlugins. Its editor requests (resize, show, hide and closed) update the
	// slot's tracked editor and post the change's event.
	class SlotInstances::EngineHost final : public plugin::Host,
											public plugin::HostParams,
											public plugin::HostNoteNames,
											public plugin::HostState,
											public plugin::HostGui,
											public plugin::HostPlayback,
											public plugin::HostContextMenu,
											public plugin::HostMenuPopup
	{
	public:
		EngineHost(std::shared_ptr<Shared> shared, std::shared_ptr<std::atomic<bool>> restart,
			std::weak_ptr<Instance> instance)
			: m_shared(std::move(shared)), m_restart(std::move(restart)), m_instance(std::move(instance))
		{
		}

		void requestRestart() override
		{
			m_restart->store(true);
			// Posting a command isn't real-time safe; a request from an audio thread waits for the next graph build.
			// Plugins in host processes ask on the IPC thread.
			if (!m_shared->closing && !rt::isRealtimeContext())
				m_shared->changed();
		}
		void requestProcess() override {}
		void requestCallback() override {}
		void* extension(std::string_view id) override
		{
			return plugin::provide<plugin::HostParams, plugin::HostNoteNames, plugin::HostState, plugin::HostGui,
				plugin::HostPlayback, plugin::HostContextMenu, plugin::HostMenuPopup>(this, id);
		}

		// HostContextMenu and HostMenuPopup: GNUbase's entries for a parameter (or the whole plugin) and the popup
		// at the click. The plugin asks on its main thread (the job thread of a host process); the menu is built from
		// the snapshot the command thread left, and the UI follows the menu events that the engine announces.
		bool populateHostContextMenu(uint32_t param, std::vector<plugin::MenuItem>& items) override
		{
			std::vector<hostmenu::Item> menu;
			bool hasParameter = false;
			if (!hostMenuItems(param, menu, hasParameter))
				return false;
			items = hostmenu::menuItems(menu);
			return true;
		}
		bool performHostContextMenuAction(uint32_t param, uint32_t action) override
		{
			const std::shared_ptr<Instance> instance = m_instance.lock();
			if (!instance)
				return false;
			const bool editor = action == hostmenu::g_remoteControlEditor;
			const bool parameter = action == hostmenu::g_readAutomation || action == hostmenu::g_writeAutomation ||
				action == hostmenu::g_addQuickControl || hostmenu::isQuickControlSlotAction(action);
			if (!editor && !parameter)
				return false;
			if (parameter && param == plugin::g_noParam)
				return false;
			std::shared_ptr<const hostmenu::Snapshot> data;
			{
				const std::scoped_lock lock(m_shared->hostMenuMutex);
				data = m_shared->hostMenuData;
			}
			if (!data)
				return false;
			const auto slot = data->slots.find(instance->slot);
			if (slot == data->slots.end())
				return false;
			if (parameter)
			{
				std::string name;
				if (!hostMenuParameterName(*instance, param, name))
					return false;
			}
			if (!editor && action != hostmenu::g_addQuickControl && !hostmenu::isQuickControlSlotAction(action) &&
				slot->second.track == 0 && slot->second.bus == 0)
				return false;
			if ((action == hostmenu::g_addQuickControl || hostmenu::isQuickControlSlotAction(action)) &&
				slot->second.track == 0)
				return false;
			std::function<void(uint64_t, uint32_t, uint32_t)> perform;
			{
				const std::scoped_lock lock(m_shared->hostMenuMutex);
				perform = m_shared->hostMenuAction;
			}
			if (!perform)
				return false;
			perform(instance->slot, param, action);
			return true;
		}
		bool hostContextMenuCanPopup() const override { return true; }
		bool hostContextMenuPopup(uint32_t param, int32_t x, int32_t y) override
		{
			const std::shared_ptr<Instance> instance = m_instance.lock();
			if (!instance)
				return false;
			std::vector<hostmenu::Item> menu;
			bool hasParameter = false;
			if (!hostMenuItems(param, menu, hasParameter))
				return false;
			return openHostMenu(*instance, param, hasParameter, menu, {}, x, y, false) != 0;
		}
		uint32_t popUpHostMenu(
			uint32_t param, const std::vector<plugin::MenuItem>& items, int32_t x, int32_t y) override
		{
			const std::shared_ptr<Instance> instance = m_instance.lock();
			if (!instance)
				return 0;
			std::vector<hostmenu::Item> menu;
			bool hasParameter = false;
			if (!hostMenuItems(param, menu, hasParameter))
				return 0;
			hostmenu::appendPluginItems(items, menu);
			std::vector<uint32_t> actions;
			for (const plugin::MenuItem& item : items)
				if (item.kind == plugin::MenuItem::Kind::Entry && item.enabled)
					actions.push_back(item.action);
			return openHostMenu(*instance, param, hasParameter, menu, std::move(actions), x, y, true);
		}

		void markStateDirty() override
		{
			if (rt::isRealtimeContext() || m_shared->closing)
				return;
			if (const std::shared_ptr<Instance> instance = m_instance.lock())
			{
				instance->dirty = true;
				m_shared->changed();
			}
		}

		void playbackRequest(const plugin::PlaybackRequest& request) override
		{
			if (rt::isRealtimeContext() || m_shared->closing || !m_shared->playback)
				return;
			try
			{
				m_shared->playback(request);
			}
			catch (const std::exception& error)
			{
				logging::warning("A plugin's playback request failed: {}", error.what());
			}
		}

		void rescanParams(uint32_t what) override
		{
			// The rescans come from the plugin's main thread; nothing from an audio thread is acted on.
			if (what == 0 || rt::isRealtimeContext() || m_shared->closing)
				return;
			const std::shared_ptr<Instance> instance = m_instance.lock();
			if (!instance)
				return;
			const std::shared_ptr<PluginSlot> processor = instance->currentProcessor();
			if (!processor || !processor->refreshParameters(what))
				return;
			const bool renamed = instance->readNoteNames();                  // another preset may name other keys
			const bool expressionsChanged = instance->readNoteExpressions(); // and list other expressions
			if (instance->pendingLoads.load(std::memory_order_acquire) != 0)
			{
				// The load's finish command brings its parameters to the document; don't pre-empt it. It brings no
				// names, and the load job won't find these new again.
				if (renamed || expressionsChanged)
					m_shared->changed();
				return;
			}
			instance->rescans.fetch_or(what, std::memory_order_release);
			m_shared->changed();
		}
		void noteNamesChanged() override
		{
			if (rt::isRealtimeContext() || m_shared->closing)
				return;
			if (const std::shared_ptr<Instance> instance = m_instance.lock(); instance && instance->readNoteNames())
				m_shared->changed();
		}
		void requestParamFlush() override
		{
			// An active plugin reports its changes with its next block. While a plugin is inactive, it asks on its main
			// thread, e.g. for a knob turned in its editor.
			const std::shared_ptr<Instance> instance = m_instance.lock();
			if (instance && !rt::isRealtimeContext() && !m_shared->closing)
				postFlush(*m_shared, instance);
		}

		// HostGui: the plugin's editor asks its host to resize, show, hide or close its window. The engine records the
		// change and announces it as an editor event; the host process's frame window (or the UI) follows the events.
		bool guiRequestResize(uint32_t width, uint32_t height) override
		{
			if (width == 0 || height == 0 || rt::isRealtimeContext() || m_shared->closing)
				return false;
			const std::shared_ptr<Instance> instance = m_instance.lock();
			if (!instance)
				return false;
			bool resized = false;
			{
				const std::scoped_lock lock(instance->mutex);
				if (!instance->editor || !instance->guiOpen)
					return false;
				if (instance->editor->width != width || instance->editor->height != height)
				{
					instance->editor->width = width;
					instance->editor->height = height;
					m_shared->recordEditorEvent({EditorEvent::Kind::Resized, instance->slot, width, height});
					resized = true;
				}
			}
			if (resized)
				m_shared->changed();
			return true;
		}

		bool guiRequestShow() override { return setEditorShown(true); }
		bool guiRequestHide() override { return setEditorShown(false); }

		void guiClosed(bool destroyed) override
		{
			if (rt::isRealtimeContext() || m_shared->closing)
				return;
			const std::shared_ptr<Instance> instance = m_instance.lock();
			if (!instance)
				return;
			std::shared_ptr<PluginSlot> processor;
			{
				const std::scoped_lock lock(instance->mutex);
				if (!instance->editor)
					return;
				instance->editor.reset();
				instance->guiOpen = false;
				processor = instance->processor;
				m_shared->recordEditorEvent({EditorEvent::Kind::Closed, instance->slot});
			}
			if (processor && !processor->lost())
			{
				if (auto* gui = plugin::extension<plugin::Gui>(processor->plugin()))
				{
					if (!destroyed)
						static_cast<void>(gui->guiHide());
					gui->guiDestroy();
				}
			}
			m_shared->changed();
		}

		void guiFrameMoved(int32_t x, int32_t y, uint32_t width, uint32_t height) override
		{
			if (rt::isRealtimeContext() || m_shared->closing || width == 0 || height == 0)
				return;
			const std::shared_ptr<Instance> instance = m_instance.lock();
			if (!instance)
				return;
			bool changed = false;
			{
				const std::scoped_lock lock(instance->mutex);
				if (!instance->editor || !instance->guiOpen || instance->editor->floating || instance->editor->docked)
					return;
				const plugin::EditorArea bounds{x, y, width, height};
				if (!instance->editor->frame || !(*instance->editor->frame == bounds))
				{
					instance->editor->frame = bounds;
					EditorEvent event{EditorEvent::Kind::Frame, instance->slot};
					event.x = x;
					event.y = y;
					event.width = width;
					event.height = height;
					m_shared->recordEditorEvent(event);
					changed = true;
				}
			}
			if (changed)
				m_shared->changed();
		}

		// A key the editor didn't handle: announced as an editor event, so the UI runs the key command bound to it.
		void guiKeyUnhandled(const plugin::KeyEvent& key) override
		{
			if (rt::isRealtimeContext() || m_shared->closing)
				return;
			const std::shared_ptr<Instance> instance = m_instance.lock();
			if (!instance)
				return;
			{
				const std::scoped_lock lock(instance->mutex);
				if (!instance->editor || !instance->guiOpen)
					return;
			}
			EditorEvent event{EditorEvent::Kind::Key, instance->slot};
			event.scancode = key.scancode;
			event.character = key.character;
			event.modifiers = key.modifiers;
			event.down = key.down;
			event.repeat = key.repeat;
			m_shared->recordEditorEvent(event);
			m_shared->changed();
		}

		// A press in the editor's frame or its view: announced as an editor event, so that the UI closes the menus its
		// editor header has open, where a click into the editor reaches none of its elements (#69).
		void guiFramePressed() override
		{
			if (rt::isRealtimeContext() || m_shared->closing)
				return;
			const std::shared_ptr<Instance> instance = m_instance.lock();
			if (!instance)
				return;
			{
				const std::scoped_lock lock(instance->mutex);
				if (!instance->editor || !instance->guiOpen)
					return;
			}
			m_shared->recordEditorEvent(EditorEvent{EditorEvent::Kind::Pressed, instance->slot});
			m_shared->changed();
		}

	private:
		bool hostMenuItems(uint32_t param, std::vector<hostmenu::Item>& items, bool& hasParameter) const
		{
			const std::shared_ptr<Instance> instance = m_instance.lock();
			if (!instance)
				return false;
			std::shared_ptr<const hostmenu::Snapshot> data;
			{
				const std::scoped_lock lock(m_shared->hostMenuMutex);
				data = m_shared->hostMenuData;
			}
			if (!data)
				return false;
			hasParameter = param != plugin::g_noParam;
			std::string name;
			if (hasParameter && !hostMenuParameterName(*instance, param, name))
				return false;
			return hostmenu::hostItems(*data, instance->slot, param, name, hasParameter, items);
		}
		static bool hostMenuParameterName(Instance& instance, uint32_t param, std::string& name)
		{
			const std::shared_ptr<PluginSlot> processor = instance.currentProcessor();
			if (!processor || processor->failed())
				return false;
			for (const PluginParameter& each : processor->parameters())
				if (each.info.id == param)
				{
					name = each.info.name;
					return true;
				}
			return false;
		}
		uint32_t openHostMenu(Instance& instance, uint32_t param, bool hasParameter,
			const std::vector<hostmenu::Item>& items, std::vector<uint32_t> actions, int32_t x, int32_t y,
			bool pluginPopup)
		{
			const std::shared_ptr<PluginSlot> processor = instance.currentProcessor();
			uint32_t popup = 0;
			uint32_t previous = 0;
			{
				const std::scoped_lock lock(instance.mutex);
				previous = instance.menuPopup;
				if (++instance.nextMenuPopup == 0)
					++instance.nextMenuPopup;
				popup = instance.nextMenuPopup;
				instance.menuPopup = popup;
				instance.menuParameter = param;
				instance.menuEpoch = processor ? processor->epoch() : 0;
				instance.menuHadEditor = instance.editor && instance.guiOpen;
				instance.menuActions = std::move(actions);
			}
			if (previous != 0)
				m_shared->recordHostMenuEvent(
					HostMenuEvent{false, instance.slot, previous, {{"slot", instance.slot}, {"popup", previous}}, {}});
			Json data = {{"slot", instance.slot}, {"popup", popup},
				{"parameter", hasParameter ? Json(param) : Json(nullptr)}, {"x", x}, {"y", y},
				{"items", hostmenu::itemsJson(items)}};
			m_shared->recordHostMenuEvent(
				HostMenuEvent{true, instance.slot, popup, std::move(data), instance.menuActions, pluginPopup});
			m_shared->changed();
			return popup;
		}
		bool setEditorShown(bool shown)
		{
			if (rt::isRealtimeContext() || m_shared->closing)
				return false;
			const std::shared_ptr<Instance> instance = m_instance.lock();
			if (!instance)
				return false;
			bool changed = false;
			{
				const std::scoped_lock lock(instance->mutex);
				if (!instance->editor || !instance->guiOpen)
					return false;
				if (instance->editor->shown != shown)
				{
					instance->editor->shown = shown;
					m_shared->recordEditorEvent(
						{shown ? EditorEvent::Kind::Shown : EditorEvent::Kind::Hidden, instance->slot});
					changed = true;
				}
			}
			if (changed)
				m_shared->changed();
			return true;
		}

		std::shared_ptr<Shared> m_shared;
		std::shared_ptr<std::atomic<bool>> m_restart;
		std::weak_ptr<Instance> m_instance;
	};

	SlotInstances::SlotInstances(HostManager& jobs, std::function<void()> changed,
		std::function<bool(uint64_t generation)> retired, Factory factory, RemoteFactory remote,
		rt::MpmcQueue<ParameterChange>* changes, std::function<bool(const std::string& plugin)> known,
		std::function<void(const plugin::PlaybackRequest&)> playback)
		: m_shared(std::make_shared<Shared>(jobs, std::move(changed), std::move(retired), std::move(factory),
			  std::move(remote), changes, std::move(known), std::move(playback))),
		  m_retirer([shared = m_shared] { retireWhenDue(*shared); })
	{
	}

	void SlotInstances::setFactory(Factory factory)
	{
		const std::scoped_lock lock(m_shared->factoryMutex);
		m_shared->factory = std::move(factory);
	}

	SlotInstances::~SlotInstances()
	{
		m_shared->closing = true;
		wake();
		try
		{
			m_retirer.join(); // it queued the work of the retirements left, which runs before the jobs below
			std::vector<std::shared_ptr<Instance>> instances = m_leaving;
			for (const auto& [slot, instance] : m_instances)
				instances.push_back(instance);
			for (const std::shared_ptr<Instance>& instance : instances)
				post(
					[instance]
					{
						instance->closeGui();
						const std::shared_ptr<PluginSlot> processor = instance->currentProcessor();
						if (processor)
							processor->destroy();
					});
			// Done once the jobs before an empty one are.
			m_shared->jobs.run([] {}).get();
		}
		catch (const std::exception& error)
		{
			logging::warning("Plugin slots: destroying their plugins failed: {}", error.what());
		}
	}

	void SlotInstances::post(std::function<void()> job)
	{
		// The future isn't needed: a job reports through its instance.
		static_cast<void>(m_shared->jobs.run(std::move(job)));
	}

	void SlotInstances::start(const std::shared_ptr<Instance>& instance, const Wanted& wanted)
	{
		const std::shared_ptr<Shared> shared = m_shared;
		const double sampleRate = m_sampleRate;
		const uint32_t maxFrames = m_maxFrames;
		post(
			[shared, instance, slot = std::make_shared<const RenderSlot>(*wanted.slot), channels = wanted.channels,
				external = wanted.external, externalInstrument = wanted.externalInstrument, sampleRate, maxFrames]
			{
				if (shared->closing)
					return;
				try
				{
					const auto [factory, remote] = shared->factories();
					instance->set(make(factory, remote, *instance->host, *slot, channels, sampleRate, maxFrames,
						shared->mode.load(), shared->changes, external.get(), externalInstrument.get()));
					instance->readNoteNames();
					instance->readNoteExpressions();
				}
				catch (const std::exception& error)
				{
					logging::warning("Plugin slot {}: {} failed: {}", slot->id, slot->plugin, error.what());
					instance->set({nullptr, "failed"});
					const std::scoped_lock lock(instance->mutex);
					instance->unknown = dynamic_cast<const UnknownPlugin*>(&error) != nullptr;
					instance->failedWith = error.what();
				}
				if (!shared->closing)
					shared->changed();
			});
	}

	void SlotInstances::update(const std::vector<Wanted>& slots, double sampleRate, uint32_t maxFrames)
	{
		const auto closeMenu = [this](const std::shared_ptr<Instance>& instance)
		{
			uint32_t popup = 0;
			{
				const std::scoped_lock lock(instance->mutex);
				popup = instance->menuPopup;
				instance->menuPopup = 0;
				instance->menuActions.clear();
			}
			if (popup != 0)
				m_shared->recordHostMenuEvent(
					HostMenuEvent{false, instance->slot, popup, {{"slot", instance->slot}, {"popup", popup}}, {}});
		};
		m_sampleRate = sampleRate;
		m_maxFrames = maxFrames;
		std::set<uint64_t> wanted;
		for (const Wanted& want : slots)
		{
			const RenderSlot& slot = *want.slot;
			wanted.insert(slot.id);
			std::shared_ptr<Instance>& instance = m_instances[slot.id];
			if (instance && instance->leaving)
				continue; // retire comes first
			if (instance && instance->found(m_shared->known))
				instance.reset(); // it has no plugin to destroy; a new one makes it, with the slot's saved state
			if (instance &&
				(instance->plugin != slot.plugin || instance->channels != want.channels ||
					instance->instrument != want.instrument || instance->state != slot.state ||
					!sameSetup(instance->external.get(), want.external.get()) ||
					!sameSetup(instance->externalInstrument.get(), want.externalInstrument.get())))
			{
				// Another plugin, the channel's format changed, another state, e.g. from another file, or external
				// hardware connected in another way: a new instance.
				if (instance->clearEditor())
					recordClosed(m_closedEditors, slot.id);
				closeMenu(instance);
				instance->action = Action::Destroy;
				m_leaving.push_back(instance);
				instance.reset();
			}
			if (!instance)
			{
				instance = std::make_shared<Instance>();
				instance->slot = slot.id;
				instance->generation = ++m_nextGeneration;
				instance->plugin = slot.plugin;
				instance->channels = want.channels;
				instance->instrument = want.instrument;
				instance->state = slot.state;
				instance->external = want.external;
				instance->externalInstrument = want.externalInstrument;
				instance->host = std::make_shared<EngineHost>(m_shared, instance->restart, instance);
				instance->triedRate = sampleRate;
				instance->triedFrames = maxFrames;
				instance->inactive = inactiveParameters(slot);
				start(instance, want);
				continue;
			}

			std::shared_ptr<PluginSlot> processor;
			std::string status;
			{
				const std::scoped_lock lock(instance->mutex);
				processor = instance->processor;
				status = instance->status;
			}
			instance->inactive = inactiveParameters(slot);
			if (!processor)
				continue; // a job is on it, or there is no plugin
			const bool valuesChanged = processor->setParameters(setParameters(slot), ownParameters(slot));
			if (valuesChanged && !slot.active)
				postFlush(*m_shared, instance); // no block takes the values to the plugin once it is inactive
			if (status == "loading")
				continue; // a job is on it
			processor->setBypass(slot.bypass);
			// Other output ports: the plugin switches them only while inactive.
			const bool outputs = processor->setOutputs(slot.outputs);
			const bool sideChain = processor->setSideChainEnabled(slot.sideChainEnabled);
			const bool restart = instance->restart->exchange(false) || outputs || sideChain;
			const bool ready = status == "active" && processor->activeFor(sampleRate, maxFrames) && !restart;
			if (slot.active && ready)
			{
				instance->inGraph = true;
				continue;
			}
			if (!slot.active && status == "inactive" && !instance->inGraph)
				continue;
			if (slot.active && status == "failed" && !restart && instance->triedRate == sampleRate &&
				instance->triedFrames == maxFrames)
				continue;
			instance->action = slot.active ? Action::Reactivate : Action::Deactivate;
			if (slot.active)
			{
				instance->triedRate = sampleRate;
				instance->triedFrames = maxFrames;
			}
			// Out of the graph first, if it is in one: retire acts once the audio thread runs a graph without it.
			instance->inGraph = false;
			instance->leaving = true;
			m_leaving.push_back(instance);
		}
		for (auto instance = m_instances.begin(); instance != m_instances.end();)
		{
			if (wanted.count(instance->first) != 0)
			{
				++instance;
				continue;
			}
			if (instance->second->clearEditor())
				recordClosed(m_closedEditors, instance->first);
			closeMenu(instance->second);
			instance->second->action = Action::Destroy;
			instance->second->inGraph = false;
			m_leaving.push_back(instance->second);
			instance = m_instances.erase(instance);
		}
	}

	void SlotInstances::setLowLatency(uint64_t slot, bool enabled)
	{
		const auto found = m_instances.find(slot);
		if (found == m_instances.end())
			return;
		const std::shared_ptr<Instance>& instance = found->second;
		if (instance->leaving || instance->askedLowLatency == enabled)
			return; // retire comes first, or it was asked already
		{
			const std::scoped_lock lock(instance->mutex);
			if (instance->status == "loading")
				return; // a job is on it, and the graph is built again after
		}
		instance->askedLowLatency = enabled;
		if (instance->lowLatency == enabled)
			return; // it refused to leave this mode
		instance->action = Action::LowLatency;
		// Out of the graph first, if it is in one: retire acts once the audio thread runs a graph without it.
		instance->inGraph = false;
		instance->leaving = true;
		m_leaving.push_back(instance);
	}

	bool SlotInstances::lowLatency(uint64_t slot) const
	{
		const auto found = m_instances.find(slot);
		return found != m_instances.end() && found->second->lowLatency;
	}

	bool SlotInstances::refusedLowLatency(uint64_t slot) const
	{
		const auto found = m_instances.find(slot);
		return found != m_instances.end() && found->second->askedLowLatency && !found->second->lowLatency;
	}

	bool SlotInstances::hasLowLatency(uint64_t slot) const
	{
		const auto found = m_instances.find(slot);
		if (found == m_instances.end())
			return false;
		const std::shared_ptr<PluginSlot> processor = found->second->currentProcessor();
		return processor != nullptr && plugin::extension<plugin::LowLatency>(processor->plugin()) != nullptr;
	}

	std::shared_ptr<PluginSlot> SlotInstances::processor(uint64_t slot) const
	{
		const auto found = m_instances.find(slot);
		if (found == m_instances.end() || !found->second->inGraph)
			return nullptr;
		const std::scoped_lock lock(found->second->mutex);
		return found->second->processor;
	}

	void SlotInstances::resetPeakLoads()
	{
		for (const auto& [slot, instance] : m_instances)
			if (const std::shared_ptr<PluginSlot> processor = instance->currentProcessor())
				processor->resetPeakLoad();
	}

	std::vector<PluginParameter> SlotInstances::pluginParameters(uint64_t slot) const
	{
		const auto found = m_instances.find(slot);
		if (found == m_instances.end())
			return {};
		const std::scoped_lock lock(found->second->mutex);
		return found->second->processor ? found->second->processor->parameters() : std::vector<PluginParameter>{};
	}

	std::vector<plugin::AudioPortInfo> SlotInstances::outputPorts(uint64_t slot) const
	{
		const auto found = m_instances.find(slot);
		const std::shared_ptr<PluginSlot> processor =
			found != m_instances.end() ? found->second->currentProcessor() : nullptr;
		return processor ? processor->outputPorts() : std::vector<plugin::AudioPortInfo>{};
	}

	std::vector<plugin::AudioPortInfo> SlotInstances::sideChainInputs(uint64_t slot) const
	{
		const auto found = m_instances.find(slot);
		const std::shared_ptr<PluginSlot> processor =
			found != m_instances.end() ? found->second->currentProcessor() : nullptr;
		return processor ? processor->sideChainInputs() : std::vector<plugin::AudioPortInfo>{};
	}

	std::vector<plugin::RemoteControlsPage> SlotInstances::remoteControls(uint64_t slot) const
	{
		const auto found = m_instances.find(slot);
		if (found == m_instances.end())
			return {};
		const std::shared_ptr<PluginSlot> processor = found->second->currentProcessor();
		return processor ? processor->remoteControlsPages() : std::vector<plugin::RemoteControlsPage>{};
	}

	std::vector<plugin::NoteName> SlotInstances::noteNames(uint64_t slot) const
	{
		const auto found = m_instances.find(slot);
		if (found == m_instances.end())
			return {};
		const std::scoped_lock lock(found->second->mutex);
		return found->second->noteNames;
	}

	std::vector<plugin::KeySwitch> SlotInstances::keySwitches(uint64_t slot, const std::string& plugin) const
	{
		const auto found = m_instances.find(slot);
		if (found == m_instances.end() || found->second->plugin != plugin)
			return {};
		const std::shared_ptr<PluginSlot> processor = found->second->currentProcessor();
		return processor ? processor->keySwitches() : std::vector<plugin::KeySwitch>{};
	}

	std::vector<plugin::NoteExpressionInfo> SlotInstances::noteExpressions(
		uint64_t slot, const std::string& plugin) const
	{
		const auto found = m_instances.find(slot);
		if (found == m_instances.end() || found->second->plugin != plugin)
			return {};
		const std::scoped_lock lock(found->second->mutex);
		return found->second->noteExpressions;
	}

	std::vector<plugin::NoteExpressionInfo> SlotInstances::liveNoteExpressions(
		uint64_t slot, const std::string& plugin, uint32_t port, uint32_t channel) const
	{
		const auto found = m_instances.find(slot);
		if (found == m_instances.end() || found->second->plugin != plugin)
			return {};
		const std::shared_ptr<PluginSlot> processor = found->second->currentProcessor();
		return processor ? processor->noteExpressions(port, channel) : std::vector<plugin::NoteExpressionInfo>{};
	}

	std::map<uint64_t, uint32_t> SlotInstances::takeRescans()
	{
		std::map<uint64_t, uint32_t> rescans;
		for (const auto& [slot, instance] : m_instances)
		{
			const uint32_t what = instance->rescans.exchange(0, std::memory_order_acq_rel);
			if (what != 0)
				rescans.emplace(slot, what);
		}
		return rescans;
	}

	ParameterText SlotInstances::parameterValueToText(uint64_t slot, uint32_t parameter, double value) const
	{
		const auto found = m_instances.find(slot);
		if (found == m_instances.end())
			return {};
		const std::shared_ptr<PluginSlot> processor = found->second->currentProcessor();
		return processor ? processor->paramValueToText(parameter, value) : ParameterText{};
	}

	ParameterNumber SlotInstances::parameterTextToValue(uint64_t slot, uint32_t parameter, std::string_view text) const
	{
		const auto found = m_instances.find(slot);
		if (found == m_instances.end())
			return {};
		const std::shared_ptr<PluginSlot> processor = found->second->currentProcessor();
		return processor ? processor->paramTextToValue(parameter, text) : ParameterNumber{};
	}

	void SlotInstances::adoptState(uint64_t slot, std::shared_ptr<const std::vector<uint8_t>> state)
	{
		const auto found = m_instances.find(slot);
		if (found != m_instances.end())
			found->second->state = std::move(state);
	}

	void SlotInstances::restoreState(uint64_t slot, std::shared_ptr<const std::vector<uint8_t>> before)
	{
		const auto found = m_instances.find(slot);
		if (found == m_instances.end())
			return;
		static_cast<void>(m_shared->jobs.run(
			[shared = m_shared, instance = found->second, before = std::move(before)]
			{
				const std::shared_ptr<PluginSlot> processor = shared->closing ? nullptr : instance->currentProcessor();
				if (!processor || !processor->restoreState(*before))
					return;
				static_cast<void>(instance->readNoteNames());
				static_cast<void>(instance->readNoteExpressions());
				// The plugin's own rescan may have come while the load's job still held it back.
				instance->rescans.fetch_or(plugin::HostParams::Values, std::memory_order_release);
				shared->changed();
			}));
	}

	SlotInstances::PendingLoad SlotInstances::load(uint64_t slot, std::function<bool(PluginSlot&)> action)
	{
		auto promise = std::make_shared<std::promise<PresetResult>>();
		std::future<PresetResult> future = promise->get_future();
		const auto found = m_instances.find(slot);
		if (found == m_instances.end())
		{
			promise->set_value({});
			return {0, std::move(future), {}};
		}
		const std::shared_ptr<Instance> instance = found->second;
		const uint64_t generation = instance->generation;
		const std::shared_ptr<Shared> shared = m_shared;
		instance->pendingLoads.fetch_add(1, std::memory_order_acq_rel);
		// Decrements once when the job that waits for the load lets this go, keeping the instance alive meanwhile.
		std::shared_ptr<void> token(instance.get(),
			[instance](void*) noexcept { instance->pendingLoads.fetch_sub(1, std::memory_order_acq_rel); });
		try
		{
			static_cast<void>(shared->jobs.run(
				[shared, instance, promise, inactive = instance->inactive, action = std::move(action)]
				{
					try
					{
						PresetResult result;
						const std::shared_ptr<PluginSlot> processor =
							shared->closing ? nullptr : instance->currentProcessor();
						if (processor)
							processor->giveParameters(inactive);
						if (processor && !processor->saveState(result.before, plugin::StateContext::Project))
							result.before.clear();
						if (processor && action(*processor))
						{
							result.ok = true;
							result.parameters = processor->parameters();
							static_cast<void>(processor->saveState(result.state, plugin::StateContext::Project));
						}
						const bool renamed = result.ok && instance->readNoteNames();
						const bool expressionsChanged = result.ok && instance->readNoteExpressions();
						promise->set_value(std::move(result));
						if ((renamed || expressionsChanged) && !shared->closing)
							shared->changed();
					}
					catch (...)
					{
						promise->set_exception(std::current_exception());
					}
				}));
		}
		catch (...)
		{
			promise->set_exception(std::current_exception());
			return {generation, std::move(future), {}};
		}
		return {generation, std::move(future), LoadHold(std::move(token))};
	}

	SlotInstances::PendingSave SlotInstances::saveState(
		uint64_t slot, plugin::StateContext context, const std::map<uint32_t, double>& own)
	{
		auto promise = std::make_shared<std::promise<StateResult>>();
		std::future<StateResult> future = promise->get_future();
		const auto found = m_instances.find(slot);
		if (found == m_instances.end())
		{
			promise->set_value({});
			return {0, std::move(future)};
		}
		const std::shared_ptr<Instance> instance = found->second;
		const uint64_t generation = instance->generation;
		const std::shared_ptr<Shared> shared = m_shared;
		try
		{
			static_cast<void>(shared->jobs.run(
				[shared, instance, promise, context, own, inactive = instance->inactive]
				{
					try
					{
						StateResult result;
						const std::shared_ptr<PluginSlot> processor =
							shared->closing ? nullptr : instance->currentProcessor();
						if (processor)
						{
							processor->giveParameters(inactive);
							result.ok = processor->saveState(result.data, context, own);
						}
						promise->set_value(std::move(result));
					}
					catch (...)
					{
						promise->set_exception(std::current_exception());
					}
				}));
		}
		catch (...)
		{
			promise->set_exception(std::current_exception());
		}
		return {generation, std::move(future)};
	}

	void SlotInstances::LiveState::store(
		const std::string& slotPlugin, State& slotState, std::map<uint32_t, double>& slotParameters) const
	{
		const bool sameBase = slotState == base || (slotState && base && *slotState == *base);
		if (slotPlugin != plugin || !sameBase)
			return;
		slotState = state;
		for (const auto& [parameter, value] : parameters)
		{
			const auto set = slotParameters.find(parameter);
			if (set == slotParameters.end() || set->second != value.set)
				continue;
			if (value.reported)
				set->second = *value.reported;
			else
				slotParameters.erase(set);
		}
		for (const auto& [parameter, value] : automated)
			slotParameters[parameter] = value;
	}

	bool SlotInstances::PendingStates::wait(std::chrono::milliseconds timeout) const
	{
		return !m_saved.valid() || m_saved.wait_for(timeout) == std::future_status::ready;
	}

	SlotInstances::LiveStates SlotInstances::PendingStates::get(std::vector<uint64_t>* outdated) const
	{
		const std::scoped_lock lock(m_saves->mutex);
		if (outdated != nullptr)
			outdated->assign(m_saves->waiting.begin(), m_saves->waiting.end());
		LiveStates states;
		for (const std::shared_ptr<Instance>& instance : m_instances)
		{
			const auto saved = m_saves->states.find(instance->slot);
			if (const std::optional<LiveState> live =
					saved != m_saves->states.end() ? saved->second : instance->savedLast())
				states.emplace(instance->slot, *live);
		}
		return states;
	}

	SlotInstances::PendingStates SlotInstances::saveStates(const std::optional<std::vector<uint64_t>>& slots) const
	{
		PendingStates pending;
		std::vector<std::pair<std::shared_ptr<Instance>, LiveState::State>> running;
		for (const auto& [slot, instance] : m_instances)
		{
			if (processors::findBuiltinPlugin(instance->plugin) != nullptr ||
				(slots && std::find(slots->begin(), slots->end(), slot) == slots->end()))
				continue;
			pending.m_instances.push_back(instance);
			// Without one that runs there is nothing to wait for, such as other plugins that are being made.
			if (const std::shared_ptr<PluginSlot> processor = instance->currentProcessor();
				processor && !processor->failed())
			{
				running.emplace_back(instance, instance->state);
				pending.m_saves->waiting.insert(slot);
			}
			else
			{
				pending.m_saves->states.emplace(slot, instance->savedLast());
			}
		}
		pending.m_patience = m_shared->jobs.statesDeadline();
		if (!running.empty())
			pending.m_saved = m_shared->jobs
								  .run(
									  [shared = m_shared, running = std::move(running), saves = pending.m_saves]
									  {
										  for (const auto& [instance, base] : running)
										  {
											  const bool saved = !shared->closing && instance->saveLive(base);
											  std::optional<LiveState> live = instance->savedLast();
											  const std::scoped_lock lock(saves->mutex);
											  saves->states.emplace(instance->slot, std::move(live));
											  if (saved)
												  saves->waiting.erase(instance->slot);
										  }
									  })
								  .share();
		return pending;
	}

	bool SlotInstances::takeStateDirty()
	{
		bool dirty = false;
		for (const auto& [slot, instance] : m_instances)
			dirty = instance->dirty.exchange(false) || dirty;
		return dirty;
	}

	SlotInstances::PendingEditor SlotInstances::openEditor(uint64_t slot, bool floating, double scale,
		const std::optional<plugin::EditorArea>& area, bool allowWindowResize)
	{
		auto promise = std::make_shared<std::promise<EditorResult>>();
		std::future<EditorResult> future = promise->get_future();
		const auto found = m_instances.find(slot);
		if (found == m_instances.end())
		{
			EditorResult failed;
			failed.error = "the slot has no plugin";
			promise->set_value(std::move(failed));
			return {0, std::move(future)};
		}
		const std::shared_ptr<Instance> instance = found->second;
		const uint64_t generation = instance->generation;
		const std::shared_ptr<Shared> shared = m_shared;
		try
		{
			static_cast<void>(shared->jobs.run(
				[shared, instance, promise, floating = floating, scale, area, allowWindowResize]() mutable
				{
					try
					{
						EditorResult result;
						{
							const std::scoped_lock lock(instance->mutex);
							if (instance->editor)
							{
								result.ok = true;
								result.floating = instance->editor->floating;
								result.width = instance->editor->width;
								result.height = instance->editor->height;
								result.canResize = instance->editor->canResize;
								result.shown = instance->editor->shown;
								result.docked = instance->editor->docked;
								result.frame = instance->editor->frame;
								result.changed = false;
								promise->set_value(std::move(result));
								return;
							}
						}
						const std::shared_ptr<PluginSlot> processor =
							shared->closing ? nullptr : instance->currentProcessor();
						auto* gui = processor ? plugin::extension<plugin::Gui>(processor->plugin()) : nullptr;
						if (!processor)
						{
							result.error = "the slot has no plugin";
						}
						else if (processor->lost())
						{
							result.error = "the plugin failed";
						}
						else if (gui == nullptr)
						{
							result.error = "the plugin has no editor";
						}
						else
						{
							const std::string owner = shared->jobs.editorOwner();
							const std::vector<plugin::WindowApi> apis = editorWindowApis(owner);
							const auto supports = [gui, &apis](bool kind)
							{
								return std::any_of(apis.begin(), apis.end(),
									[gui, kind](plugin::WindowApi api) { return gui->guiIsApiSupported(api, kind); });
							};
							if (!supports(floating) && supports(!floating))
								floating = !floating; // the plugin only has the other kind
							result.error = "the plugin's editor doesn't support this window";
							for (const plugin::WindowApi api : apis)
							{
								if (result.ok || !gui->guiIsApiSupported(api, floating))
									continue;
								result = openEditorOn(
									api, processor->plugin(), *gui, floating, scale, area, allowWindowResize, owner);
							}
							if (result.ok)
							{
								const uint64_t epoch = processor->epoch();
								const std::scoped_lock lock(instance->mutex);
								instance->editor = result;
								instance->editorEpoch = epoch;
								instance->guiOpen = true;
							}
							// A frame that the window manager placed just before the editor was known here:
							// guiFrameMoved didn't take that.
							plugin::EditorArea bounds;
							if (auto* frame = plugin::extension<plugin::GuiFrame>(processor->plugin()); result.ok &&
								!result.frame && !result.floating && !result.docked && frame != nullptr &&
								frame->guiFrameBounds(bounds))
							{
								const std::scoped_lock lock(instance->mutex);
								if (instance->editor)
									instance->editor->frame = bounds;
								result.frame = bounds;
							}
						}
						promise->set_value(std::move(result));
					}
					catch (...)
					{
						promise->set_exception(std::current_exception());
					}
				}));
		}
		catch (...)
		{
			promise->set_exception(std::current_exception());
		}
		return {generation, std::move(future)};
	}

	void SlotInstances::dockEditor(uint64_t slot, const std::optional<plugin::EditorArea>& area)
	{
		const auto found = m_instances.find(slot);
		if (found == m_instances.end())
			return;
		post(
			[shared = m_shared, instance = found->second, area]
			{
				const std::shared_ptr<PluginSlot> processor = shared->closing ? nullptr : instance->currentProcessor();
				if (!processor || processor->lost())
					return;
				{
					const std::scoped_lock lock(instance->mutex);
					if (!instance->editor || !instance->guiOpen)
						return;
				}
				auto* dock = plugin::extension<plugin::GuiDock>(processor->plugin());
				if (dock == nullptr || !dock->guiDock(area ? &*area : nullptr))
					return;
				const std::scoped_lock lock(instance->mutex);
				if (instance->editor)
					instance->editor->docked = area.has_value();
			});
	}

	void SlotInstances::setEditorScale(const std::string& plugin, double scale)
	{
		for (const auto& [slot, each] : m_instances)
		{
			if (each->plugin != plugin)
				continue;
			post(
				[shared = m_shared, instance = each, scale]
				{
					const std::shared_ptr<PluginSlot> processor =
						shared->closing ? nullptr : instance->currentProcessor();
					if (!processor || processor->lost())
						return;
					{
						const std::scoped_lock lock(instance->mutex);
						if (!instance->editor || !instance->guiOpen)
							return;
					}
					if (auto* gui = plugin::extension<plugin::Gui>(processor->plugin()))
						static_cast<void>(gui->guiSetScale(scale));
				});
		}
	}

	SlotInstances::PendingEditor SlotInstances::closeEditor(uint64_t slot)
	{
		auto promise = std::make_shared<std::promise<EditorResult>>();
		std::future<EditorResult> future = promise->get_future();
		const auto found = m_instances.find(slot);
		if (found == m_instances.end())
		{
			EditorResult closed;
			closed.ok = true;
			promise->set_value(std::move(closed));
			return {0, std::move(future)};
		}
		const std::shared_ptr<Instance> instance = found->second;
		const uint64_t generation = instance->generation;
		const std::shared_ptr<Shared> shared = m_shared;
		try
		{
			static_cast<void>(shared->jobs.run(
				[shared, instance, promise]
				{
					try
					{
						EditorResult result;
						bool guiOpen = false;
						{
							const std::scoped_lock lock(instance->mutex);
							if (!instance->editor)
							{
								result.ok = true;
								promise->set_value(std::move(result));
								return;
							}
							instance->editor.reset();
							guiOpen = instance->guiOpen;
							instance->guiOpen = false;
							result.ok = true;
						}
						const std::shared_ptr<PluginSlot> processor =
							shared->closing ? nullptr : instance->currentProcessor();
						if (guiOpen && processor && !processor->lost())
						{
							if (auto* gui = plugin::extension<plugin::Gui>(processor->plugin()))
							{
								static_cast<void>(gui->guiHide());
								gui->guiDestroy();
							}
						}
						result.changed = true;
						promise->set_value(std::move(result));
					}
					catch (...)
					{
						promise->set_exception(std::current_exception());
					}
				}));
		}
		catch (...)
		{
			promise->set_exception(std::current_exception());
		}
		return {generation, std::move(future)};
	}

	SlotInstances::PendingEditor SlotInstances::setEditorShown(uint64_t slot, bool shown)
	{
		auto promise = std::make_shared<std::promise<EditorResult>>();
		std::future<EditorResult> future = promise->get_future();
		const auto found = m_instances.find(slot);
		if (found == m_instances.end())
		{
			EditorResult failed;
			failed.error = "the slot has no plugin";
			promise->set_value(std::move(failed));
			return {0, std::move(future)};
		}
		const std::shared_ptr<Instance> instance = found->second;
		const uint64_t generation = instance->generation;
		const std::shared_ptr<Shared> shared = m_shared;
		try
		{
			static_cast<void>(shared->jobs.run(
				[shared, instance, promise, shown]() mutable
				{
					try
					{
						EditorResult result;
						const std::shared_ptr<PluginSlot> processor =
							shared->closing ? nullptr : instance->currentProcessor();
						auto* gui = processor ? plugin::extension<plugin::Gui>(processor->plugin()) : nullptr;
						if (!processor)
						{
							result.error = "the slot has no plugin";
						}
						else if (processor->lost())
						{
							result.error = "the plugin failed";
						}
						else if (gui == nullptr)
						{
							result.error = "the plugin has no editor";
						}
						else
						{
							bool open = false;
							bool currentShown = false;
							{
								const std::scoped_lock lock(instance->mutex);
								if (instance->editor && instance->guiOpen)
								{
									open = true;
									currentShown = instance->editor->shown;
								}
							}
							if (!open)
							{
								result.error = "the slot's editor isn't open";
							}
							else if (currentShown == shown)
							{
								const std::scoped_lock lock(instance->mutex);
								if (!instance->editor)
								{
									result.error = "the slot's editor isn't open";
								}
								else
								{
									result.ok = true;
									result.changed = false;
									result.floating = instance->editor->floating;
									result.width = instance->editor->width;
									result.height = instance->editor->height;
									result.canResize = instance->editor->canResize;
									result.shown = instance->editor->shown;
									result.frame = instance->editor->frame;
								}
							}
							else if (!(shown ? gui->guiShow() : gui->guiHide()))
							{
								result.error =
									shown ? "the plugin cannot show its editor" : "the plugin cannot hide its editor";
							}
							else
							{
								const std::scoped_lock lock(instance->mutex);
								if (!instance->editor)
								{
									result.error = "the slot's editor isn't open";
								}
								else
								{
									instance->editor->shown = shown;
									result.ok = true;
									result.changed = true;
									result.floating = instance->editor->floating;
									result.width = instance->editor->width;
									result.height = instance->editor->height;
									result.canResize = instance->editor->canResize;
									result.shown = shown;
									result.frame = instance->editor->frame;
								}
							}
						}
						promise->set_value(std::move(result));
					}
					catch (...)
					{
						promise->set_exception(std::current_exception());
					}
				}));
		}
		catch (...)
		{
			promise->set_exception(std::current_exception());
		}
		return {generation, std::move(future)};
	}

	void SlotInstances::setMusicalContent(uint64_t slot, plugin::MusicalContent content)
	{
		const auto found = m_instances.find(slot);
		if (found == m_instances.end())
			return;
		static_cast<void>(m_shared->jobs.run(
			[shared = m_shared, instance = found->second, content = std::move(content)]
			{
				const std::shared_ptr<PluginSlot> processor = shared->closing ? nullptr : instance->currentProcessor();
				if (!processor || processor->lost())
					return;
				if (auto* access = plugin::extension<plugin::RandomAccess>(processor->plugin()); access != nullptr)
					static_cast<void>(access->setMusicalContent(content));
			}));
	}

	std::future<SlotInstances::EditorCapture> SlotInstances::captureEditor(uint64_t slot) const
	{
		const auto found = m_instances.find(slot);
		const std::shared_ptr<Instance> instance = found == m_instances.end() ? nullptr : found->second;
		const auto capture = std::make_shared<std::packaged_task<EditorCapture()>>(
			[shared = m_shared, instance]
			{
				EditorCapture result;
				const std::shared_ptr<PluginSlot> processor =
					shared->closing || !instance ? nullptr : instance->currentProcessor();
				if (!processor)
				{
					result.error = "the slot has no plugin";
					return result;
				}
				if (processor->lost())
				{
					result.error = "the plugin failed";
					return result;
				}
				{
					const std::scoped_lock lock(instance->mutex);
					if (!instance->editor.has_value() || !instance->guiOpen)
						result.error = "the slot's editor isn't open";
				}
				const auto* gui = plugin::extension<plugin::GuiCapture>(processor->plugin());
				if (result.error.empty() && gui == nullptr)
					result.error = "the plugin has no editor";
				if (result.error.empty() && !gui->guiCapture(result.image, result.error) && result.error.empty())
					result.error = "the plugin's editor can't be captured";
				return result;
			});
		std::future<EditorCapture> result = capture->get_future();
		static_cast<void>(m_shared->jobs.run([capture] { (*capture)(); }));
		return result;
	}

	SlotInstances::PendingEditor SlotInstances::resizeEditor(uint64_t slot, uint32_t width, uint32_t height)
	{
		auto promise = std::make_shared<std::promise<EditorResult>>();
		std::future<EditorResult> future = promise->get_future();
		const auto found = m_instances.find(slot);
		if (found == m_instances.end())
		{
			EditorResult failed;
			failed.error = "the slot has no plugin";
			promise->set_value(std::move(failed));
			return {0, std::move(future)};
		}
		const std::shared_ptr<Instance> instance = found->second;
		const uint64_t generation = instance->generation;
		const std::shared_ptr<Shared> shared = m_shared;
		try
		{
			static_cast<void>(shared->jobs.run(
				[shared, instance, promise, width, height]
				{
					try
					{
						EditorResult result;
						const std::shared_ptr<PluginSlot> processor =
							shared->closing ? nullptr : instance->currentProcessor();
						auto* gui = processor ? plugin::extension<plugin::Gui>(processor->plugin()) : nullptr;
						bool editorOpen = false;
						if (processor != nullptr && gui != nullptr)
						{
							const std::scoped_lock lock(instance->mutex);
							editorOpen = instance->editor.has_value() && instance->guiOpen;
						}
						if (!processor)
						{
							result.error = "the slot has no plugin";
						}
						else if (processor->lost())
						{
							result.error = "the plugin failed";
						}
						else if (gui == nullptr)
						{
							result.error = "the plugin has no editor";
						}
						else if (!editorOpen)
						{
							result.error = "the slot's editor isn't open";
						}
						else if (!gui->guiCanResize())
						{
							result.error = "the plugin's editor cannot be resized";
						}
						else
						{
							uint32_t adjustedWidth = width;
							uint32_t adjustedHeight = height;
							if (!gui->guiAdjustSize(adjustedWidth, adjustedHeight))
							{
								result.error = "the plugin cannot adjust the editor's size";
							}
							else if (!gui->guiSetSize(adjustedWidth, adjustedHeight))
							{
								result.error = "the plugin cannot resize its editor";
							}
							else if (!gui->guiSize(result.width, result.height))
							{
								result.error = "the plugin's editor has no size";
							}
							else
							{
								result.ok = true;
								const std::scoped_lock lock(instance->mutex);
								if (instance->editor)
								{
									instance->editor->width = result.width;
									instance->editor->height = result.height;
								}
							}
						}
						promise->set_value(std::move(result));
					}
					catch (...)
					{
						promise->set_exception(std::current_exception());
					}
				}));
		}
		catch (...)
		{
			promise->set_exception(std::current_exception());
		}
		return {generation, std::move(future)};
	}

	std::set<uint64_t> SlotInstances::openEditors() const
	{
		std::set<uint64_t> open;
		for (const auto& [slot, instance] : m_instances)
			if (const std::scoped_lock lock(instance->mutex); instance->editor && instance->guiOpen)
				open.insert(slot);
		return open;
	}

	std::vector<SlotInstances::EditorEvent> SlotInstances::takeEditorEvents()
	{
		std::vector<EditorEvent> events;
		for (const uint64_t slot : std::exchange(m_closedEditors, {}))
			events.push_back({EditorEvent::Kind::Closed, slot});
		for (const auto& [slot, instance] : m_instances)
		{
			uint64_t editorEpoch = 0;
			{
				const std::scoped_lock lock(instance->mutex);
				if (!instance->editor)
					continue;
				editorEpoch = instance->editorEpoch;
			}
			const std::shared_ptr<PluginSlot> processor = instance->currentProcessor();
			if (processor && !processor->lost() && processor->epoch() == editorEpoch)
				continue;
			bool cleared = false;
			{
				const std::scoped_lock lock(instance->mutex);
				cleared = instance->editor.has_value();
				instance->editor.reset();
				instance->guiOpen = false;
			}
			if (cleared)
				events.push_back({EditorEvent::Kind::Closed, slot});
		}
		{
			const std::scoped_lock lock(m_shared->editorEventsMutex);
			std::vector<EditorEvent> added = std::exchange(m_shared->editorEvents, {});
			events.insert(events.end(), added.begin(), added.end());
		}
		return events;
	}

	void SlotInstances::setHostMenuData(std::shared_ptr<const hostmenu::Snapshot> snapshot)
	{
		const std::scoped_lock lock(m_shared->hostMenuMutex);
		m_shared->hostMenuData = std::move(snapshot);
	}

	void SlotInstances::setHostMenuAction(
		std::function<void(uint64_t slot, uint32_t parameter, uint32_t action)> action)
	{
		const std::scoped_lock lock(m_shared->hostMenuMutex);
		m_shared->hostMenuAction = std::move(action);
	}

	std::vector<SlotInstances::HostMenuEvent> SlotInstances::takeHostMenuEvents()
	{
		std::vector<HostMenuEvent> events;
		for (const auto& [slot, instance] : m_instances)
		{
			uint32_t popup = 0;
			uint64_t epoch = 0;
			bool hadEditor = false;
			{
				const std::scoped_lock lock(instance->mutex);
				popup = instance->menuPopup;
				epoch = instance->menuEpoch;
				hadEditor = instance->menuHadEditor;
			}
			if (popup == 0)
				continue;
			const std::shared_ptr<PluginSlot> processor = instance->currentProcessor();
			bool editorOpen = false;
			{
				const std::scoped_lock lock(instance->mutex);
				editorOpen = instance->editor && instance->guiOpen;
			}
			if (processor && !processor->failed() && processor->epoch() == epoch && (!hadEditor || editorOpen))
				continue;
			{
				const std::scoped_lock lock(instance->mutex);
				if (instance->menuPopup != popup)
					continue;
				instance->menuPopup = 0;
				instance->menuActions.clear();
			}
			events.push_back(HostMenuEvent{false, slot, popup, {{"slot", slot}, {"popup", popup}}, {}});
		}
		{
			const std::scoped_lock lock(m_shared->hostMenuEventsMutex);
			std::vector<HostMenuEvent> added = std::exchange(m_shared->hostMenuEvents, {});
			events.insert(events.end(), added.begin(), added.end());
		}
		return events;
	}

	void SlotInstances::hostMenuClosed(uint64_t slot, uint32_t popup, bool chosen, uint32_t action)
	{
		const auto found = m_instances.find(slot);
		if (found == m_instances.end())
			return;
		const std::shared_ptr<Instance>& instance = found->second;
		std::shared_ptr<PluginSlot> processor;
		{
			const std::scoped_lock lock(instance->mutex);
			if (instance->menuPopup != popup)
				return;
			instance->menuPopup = 0;
			instance->menuActions.clear();
			processor = instance->processor;
		}
		if (processor && !processor->failed())
			if (auto* menu = plugin::extension<plugin::MenuPopup>(processor->plugin()))
				menu->hostMenuClosed(popup, chosen, action);
	}

	bool SlotInstances::anyFound() const
	{
		return std::any_of(m_instances.begin(), m_instances.end(),
			[this](const auto& entry) { return entry.second->found(m_shared->known); });
	}

	bool SlotInstances::anyUnknown() const
	{
		return std::any_of(
			m_instances.begin(), m_instances.end(), [this](const auto& entry) { return problem(entry.first).unknown; });
	}

	SlotInstances::Problem SlotInstances::problem(uint64_t slot) const
	{
		const auto found = m_instances.find(slot);
		if (found == m_instances.end())
			return {};
		Problem problem;
		problem.found = found->second->found(m_shared->known);
		const std::scoped_lock lock(found->second->mutex);
		problem.unknown = found->second->unknown;
		problem.error = found->second->failedWith;
		return problem;
	}

	uint64_t SlotInstances::slotGeneration(uint64_t slot) const
	{
		const auto found = m_instances.find(slot);
		return found != m_instances.end() ? found->second->generation : 0;
	}

	std::future<std::vector<plugin::PresetInfo>> SlotInstances::discoverPresets(const std::string& plugin)
	{
		auto promise = std::make_shared<std::promise<std::vector<plugin::PresetInfo>>>();
		std::future<std::vector<plugin::PresetInfo>> future = promise->get_future();
		const std::shared_ptr<Shared> shared = m_shared;
		try
		{
			static_cast<void>(shared->jobs.run(
				[shared, plugin, promise]
				{
					std::vector<plugin::PresetInfo> result;
					try
					{
						if (!shared->closing)
						{
							const auto [factory, remote] = shared->factories();
							DiscoverHost host;
							const Created created = create(factory, remote, plugin, 2, host);
							if (created.failed)
								logging::warning("Plugin presets: {} doesn't initialize", plugin);
							if (created.plugin)
								if (auto* presets = plugin::extension<plugin::Presets>(*created.plugin))
									result = presets->presets();
						}
					}
					catch (const std::exception& error)
					{
						logging::warning("Plugin presets: discovering {} failed: {}", plugin, error.what());
						result.clear();
					}
					promise->set_value(std::move(result));
				}));
		}
		catch (...)
		{
			promise->set_exception(std::current_exception());
		}
		return future;
	}

	void SlotInstances::setProcessMode(plugin::ProcessMode mode) const
	{
		m_shared->mode = mode;
		for (const auto& [slot, instance] : m_instances)
			if (const std::shared_ptr<PluginSlot> processor = instance->currentProcessor())
				processor->setProcessMode(mode);
	}

	std::string SlotInstances::status(uint64_t slot) const
	{
		const auto found = m_instances.find(slot);
		if (found == m_instances.end())
			return {};
		const std::scoped_lock lock(found->second->mutex);
		return found->second->status;
	}

	std::vector<uint64_t> SlotInstances::failedSlots() const
	{
		std::vector<uint64_t> failed;
		for (const auto& [slot, instance] : m_instances)
		{
			const std::shared_ptr<PluginSlot> processor = instance->currentProcessor();
			if (processor && processor->failed() && !processor->bypassed())
				failed.push_back(slot);
		}
		return failed;
	}

	bool SlotInstances::lost(uint64_t slot) const
	{
		const auto found = m_instances.find(slot);
		const std::shared_ptr<PluginSlot> processor =
			found != m_instances.end() ? found->second->currentProcessor() : nullptr;
		return processor != nullptr && processor->lost();
	}

	void SlotInstances::wake() const noexcept
	{
		m_shared->wakes.release();
	}

	void SlotInstances::retireWhenDue(Shared& shared)
	{
		for (;;)
		{
			const bool closing = shared.closing;
			try
			{
				std::vector<std::function<void()>> due;
				{
					const std::scoped_lock lock(shared.retireMutex);
					// A graph that retires a generation retires those before it, too.
					auto retirement = shared.retirements.begin();
					for (;
						retirement != shared.retirements.end() && (closing || shared.retired(retirement->generation));
						++retirement)
						due.push_back(std::move(retirement->work));
					shared.retirements.erase(shared.retirements.begin(), retirement);
				}
				for (std::function<void()>& work : due)
					static_cast<void>(shared.jobs.run(std::move(work))); // a job reports through its instances
			}
			catch (const std::exception& error)
			{
				logging::warning("Plugin slots: retiring their plugins failed: {}", error.what());
			}
			if (closing)
				return;
			shared.wakes.wait();
		}
	}

	void SlotInstances::retire(uint64_t generation)
	{
		if (m_leaving.empty())
			return;
		struct Leaving
		{
			std::shared_ptr<Instance> instance;
			Action action;
		};
		std::vector<Leaving> leaving;
		leaving.reserve(m_leaving.size());
		for (const std::shared_ptr<Instance>& instance : m_leaving)
		{
			instance->leaving = false;
			if (instance->action != Action::Destroy)
				instance->setStatus("loading");
			leaving.push_back({instance, instance->action});
		}
		m_leaving.clear();

		const std::shared_ptr<Shared> shared = m_shared;
		const double sampleRate = m_sampleRate;
		const uint32_t maxFrames = m_maxFrames;
		{
			const std::scoped_lock lock(shared->retireMutex);
			shared->retirements.push_back({generation, [shared, leaving = std::move(leaving), sampleRate, maxFrames]
				{
					for (const Leaving& item : leaving)
						item.instance->apply(item.action, sampleRate, maxFrames);
					if (!shared->closing)
						shared->changed();
				}});
		}
		wake(); // the audio thread may have started the graph already, or no device runs
	}

}
