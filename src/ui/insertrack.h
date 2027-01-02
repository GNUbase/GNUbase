// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/enginebinding.h"
#include "ui/modulation.h"
#include "ui/modulationconnections.h"
#include "ui/pluginproblems.h"

#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Rml
{
	class Element;
	class ElementDocument;
}

// The Inserts rack shared by the inspector, the mixer strips and the channel settings window (#113,
// docs/features/plugin-slots.md), for channels with audio and top-level busses (#2913): one row per plugin slot
// with its bypass and activate switches, its name, which opens the effect selector for an empty slot, a hosted plugin's
// own editor window (#69) or the control panel of another one, its edit button, which opens and closes the same, the
// split row, and the slot's context menu; a loaded slot's control panel has the preset browser field, the Preset
// Management pop-up, the previous and next program buttons and the A/B settings switch and apply buttons at its top; an
// external effect's has Measure Delay, its delay and its gains (#1867, docs/features/external-hardware.md). A loaded
// slot's name is dragged to another slot under the same root to move the effect there, with Alt to copy it (#2914). The
// Inserts header in the rack's container gets the FX chain preset menu, which has the strip presets on the header of a
// Strip section. The effect selector
// #<prefix>-effect-menu, preset menu #<prefix>-preset-menu, slot context menu #<prefix>-insert-menu and FX chain menu
// #<prefix>-chain-menu are in the document's body. Use it on the UI thread; the binding, the strings and the root must
// outlive it.
namespace gnubase::ui
{
	class StringTable;

	class InsertRack final : private Rml::EventListener
	{
	public:
		// idPrefix names the selector and context menu in the document; stepOwner begins the names of its undo steps;
		// showAgain asks the host to show the project again, e.g. once processor.list arrives or a command is refused.
		InsertRack(EngineBinding& binding, const StringTable& strings, Rml::Element& root, const std::string& idPrefix,
			std::string stepOwner, std::function<void()> showAgain);
		~InsertRack() override;
		InsertRack(const InsertRack&) = delete;
		InsertRack& operator=(const InsertRack&) = delete;
		InsertRack(InsertRack&&) = delete;
		InsertRack& operator=(InsertRack&&) = delete;

		// Gives the header of a channel's or a bus's Strip section the strip preset menu (#3370).
		void setStripPresets(Rml::Element& header, uint64_t channel);
		// The same for the equalizer's presets (p. 481), with Invert EQ Settings (p. 480).
		void setEqPresets(Rml::Element& header, uint64_t channel);

		// The body rows of a sixteen-slot rack, each with the slot context menu set.
		std::string rowsRml() const;
		// An inspector-style section: the Inserts header and the rows.
		std::string sectionRml() const;
		// Shows the slots of channel, a channel or a top-level bus, in the rack inside container, with read the
		// project read count of the host's view.
		void show(const engine::Json& project, const engine::Json& channel, Rml::Element& container, uint64_t read);
		// Closes the open control panels.
		void closePanels() { m_openPanels.clear(); }
		// Shows a slot's control panel, e.g. for Open Destination of a modulation connection.
		void openPanel(uint64_t slot);
		// What the modulation connections of the control panels open.
		void setModulatorActions(ModulatorActions actions) { m_modulatorActions = std::move(actions); }
		// What Remote Control Editor in a loaded slot's context menu (reference manual p. 1083) asks for: the slot
		// whose plug-in the editor window shows.
		void setOpenRemoteControlEditor(std::function<void(uint64_t slot)> open)
		{
			m_openRemoteControlEditor = std::move(open);
		}
		// For a parameter context menu outside the rack (the inspector's MIDI effects): sets what the quick control
		// items add and turns the slot items off.
		void setParameterMenu(uint64_t track, const engine::Json& target, const std::string& name);
		const std::string& effectMenuId() const { return m_effectMenuId; }
		const std::string& insertMenuId() const { return m_insertMenuId; }

	private:
		void ProcessEvent(Rml::Event& event) override;
		void readProcessors();
		void readPlugins();
		void showExternalEffects(const engine::Json& effects);
		std::string externalPanelRml(const std::string& slot) const;
		// Shows the external effect called name in its control panel.
		void showExternalPanel(Rml::Element& panel, const std::string& name);
		void showExternalPanels(); // all of them
		// Sets a value of an external effect; while a command is on its way, the newest values wait for its end, as
		// each one writes the settings file.
		void setExternalEffect(const std::string& name, const std::string& field, double value);
		void sendExternalEffects();
		void measureDelay(const std::string& name);
		void setMeasureMessage(const std::string& name, const std::string& message);
		void fillEffectMenu();
		void openEffectMenu(Rml::Element& name, uint64_t channel, int slot);
		void effectMenuClick(Rml::Event& event);
		void openPresetMenu(Rml::Element& anchor, uint64_t slot, const std::string& plugin);
		void requestPresets(uint64_t slot, const std::string& plugin);
		void fillPresetMenu();
		void presetMenuClick(Rml::Element& target);
		void openInserted(uint64_t slot, const std::string& plugin);
		void togglePanel(uint64_t slot);
		// Opens the plugin's own editor, or shows the one that is open; toggles: closes one that the rack finds open.
		void openEditor(uint64_t slot, bool toggles);
		void toggleEditor(uint64_t slot);
		void editorJobEnded(const engine::Json& job);
		void presetsChanged(const engine::Event& event);
		void pluginChanged(const engine::Event& event);
		void historyChanged(const engine::Event& event);
		void requestParameters(uint64_t channel, const std::string& key);
		void requestSideChainRouting(const engine::Json& slot);
		void openSideChainRouting(uint64_t slot, bool strip = false); // strip: slot is a channel's id
		std::string hostedSlotsKey(const engine::Json& channel) const;
		std::vector<const engine::Json*> parametersOf(
			uint64_t channel, uint64_t slot, const engine::Json* builtinPlugin) const;
		// Whose presets the chain menu has: the inserts' FX chains, the channel strip's or the equalizer's.
		enum class Presets : uint8_t
		{
			FxChain,
			Strip,
			Eq,
		};
		struct PresetTexts;
		static const PresetTexts& textsOf(Presets kind);
		void openChainMenu(uint64_t channel, Presets kind);
		void setSections(uint64_t channel, engine::Json sections); // channel.set's or bus.set's keys
		void invertEqualizer(uint64_t channel);
		void dragModule(const Rml::Element& target, const Rml::Event& event);
		void fillChainMenu();
		void chainMenuClick(Rml::Element& target);
		// Names a preset of slot's plugin, which asDefault also makes its default preset, or, with a channel, an FX
		// chain preset of that channel's inserts or a strip preset of its channel strip, or of its
		// equalizer, as m_chainKind says.
		void openPresetDialog(uint64_t slot, uint64_t chainChannel = 0, bool asDefault = false);
		// The document next to the rack's one, not shown yet, or null. The strings title, unless null, names it.
		Rml::ElementDocument* loadDialog(const char* file, const char* title);
		void openPresetBrowser(uint64_t slot); // instrument-presets.rml for the slot
		// Asks for the preset the slot loaded last, for the field of its control panel, if that is open and it isn't
		// known.
		void wantPresetName(uint64_t slot);
		// The slot of the rack row that element is in, or null.
		const engine::Json* slotOf(const Rml::Element& element) const;
		void closedPresetDialog(Rml::Event& event);
		std::string presetPlugin(uint64_t slot) const;
		void insertMenuClick(Rml::Element& target);
		void changeInsert(Rml::Element& control, const Rml::Event& event);
		void assignQuickControl(int slot);
		void setMenuLabels(bool select, bool remove, bool lastPre);
		static void showDivider(Rml::Element& container, int gap);
		void setPreFaderSlots(uint64_t channel, int count);
		void dragDivider(Rml::Element& target, const Rml::Event& event);
		// Where a dragged effect goes: the slot a command puts it at, and the gap between the rows it lands in.
		struct Drop
		{
			uint64_t channel = 0;
			int index = 0;
			int gap = 0;
			bool copy = false;
			Rml::Element* rack = nullptr; // the element with the rows
		};
		std::optional<Drop> dropAt(const Rml::Event& event) const;
		void showDrop(const std::optional<Drop>& drop);
		void dragInsert(const Rml::Element& target, const Rml::Event& event);
		void showAgain();
		std::function<void(const engine::Result&)> whenRefused();
		const engine::Json* projectChannel(uint64_t id) const; // or a bus
		const engine::Json* slotAt(const engine::Json& channel, int index) const;
		uint64_t trackOfChannel(uint64_t channel) const;
		std::string stepKey(uint64_t channel, const std::string& name) const;
		std::string fieldValue(const std::string& key, const std::string& value, uint64_t read) const;
		// The parameters in a slot's control panel, as the automation plays them if it does.
		void showParameters(Rml::Element& panel, const std::string& name, uint64_t channel, const engine::Json& slot,
			const std::vector<const engine::Json*>& parameters, uint64_t read);
		// Those of the open panels whose channel's playing values the last automation.values changed.
		void showPlaying();
		// The modulation connections of the slot's control panel (#187), made anew with the panel.
		void showModulation(Rml::Element& panel, uint64_t channel, uint64_t slot);
		std::string panelRml(const std::string& slot, const std::vector<const engine::Json*>& parameters, bool hosted,
			bool settingsB, const std::string& pluginId);
		static std::string panelKey(const std::string& pluginId, const engine::Json* builtinPlugin, bool hosted,
			const std::vector<const engine::Json*>& parameters);
		std::string quickSlotsMenuRml() const;

		EngineBinding& m_binding;
		const StringTable& m_strings;
		std::string m_stepOwner;
		std::string m_effectMenuId;
		std::string m_insertMenuId;
		std::string m_presetMenuId;
		std::string m_chainMenuId;
		Rml::ObserverPtr<Rml::Element> m_root;
		Rml::ObserverPtr<Rml::Element> m_effectMenu;
		Rml::ObserverPtr<Rml::Element> m_insertMenu;
		Rml::ObserverPtr<Rml::Element> m_presetMenu;
		Rml::ObserverPtr<Rml::Element> m_presetDialog;
		Rml::ObserverPtr<Rml::Element> m_chainMenu;
		engine::Json m_chainPresets = engine::Json::array();
		uint64_t m_chainChannel = 0;
		uint64_t m_chainDialogChannel = 0;
		Presets m_chainKind = Presets::FxChain;
		Presets m_chainDialogKind = Presets::FxChain;
		Rml::ObserverPtr<Rml::Element> m_dragModule; // the strip module that a drag moves
		std::function<void()> m_showAgain;
		std::function<void(uint64_t slot)> m_openRemoteControlEditor;
		engine::Json m_processors = engine::Json::array();
		engine::Json m_plugins = engine::Json::object();
		engine::Json m_effectFavorites = engine::Json::array();
		engine::Json m_externalEffects = engine::Json::object(); // the user setting audio.externalEffects, by name
		engine::Json m_externalChanges = engine::Json::object(); // by name, the values that wait to be sent
		engine::Json m_externalSent = engine::Json::object();    // the same, those whose command is on its way
		std::map<uint64_t, std::string> m_measureJobs;           // externalEffect.measureDelay jobs, and their effects
		std::map<std::string, std::string> m_measureMessage;     // per effect, what its panel says of its measurement
		std::optional<engine::Json> m_effectFavoritesSent;
		bool m_favoritesKnown = false;
		const engine::Json* m_project = nullptr;
		uint64_t m_effectMenuChannel = 0;
		int m_effectMenuSlot = -1;
		uint64_t m_presetSlot = 0;
		std::string m_presetPlugin;
		engine::Json m_presets = engine::Json::array();
		uint64_t m_presetRequest = 0;
		uint64_t m_presetDialogSlot = 0;
		bool m_presetDialogDefault = false;
		Rml::ObserverPtr<Rml::Element> m_presetBrowser;
		std::map<uint64_t, std::string> m_presetNames; // per slot, the preset it loaded last, empty for none
		bool m_altClick = false;                       // the click being handled holds Alt, for the change it makes
		uint64_t m_menuChannel = 0;
		uint64_t m_menuTrack = 0;
		int m_menuSlot = -1;
		int m_dragDivider = -1;
		uint64_t m_dragChannel = 0;
		Rml::ObserverPtr<Rml::Element> m_dragContainer;
		uint64_t m_dragSlot = 0; // the effect being dragged to another slot
		engine::Json m_menuParameter;
		std::string m_menuName;
		std::unique_ptr<ModulatorMenu> m_modulatorMenu; // in m_insertMenu
		ModulatorActions m_modulatorActions;
		std::map<uint64_t, std::unique_ptr<ModulationConnections>> m_modulation; // of the open panels, by slot
		std::set<uint64_t> m_openPanels;
		std::set<uint64_t> m_openEditors; // the slots whose plugin's own editor is open
		// The plugin.openEditor jobs this rack started: their slots, and whether to close an editor that was open.
		std::map<uint64_t, std::pair<uint64_t, bool>> m_editorJobs;
		std::map<uint64_t, std::string> m_parametersKey;     // per channel, the hosted slots parameter.list is for
		std::map<uint64_t, engine::Json> m_parameters;       // per channel, parameter.list's parameters
		std::map<uint64_t, engine::Json> m_sideChainRouting; // per slot, plugin.sideChainRouting's answer
		Rml::ObserverPtr<Rml::Element> m_sideChainPanel;
		std::map<uint64_t, std::string> m_slotStatuses; // per slot, the status plugin.changed reported last
		PluginProblems m_problems;
		bool m_showing = false; // while show sets the controls, whose changes aren't the user's
		Subscription m_reset;
		Subscription m_settingsChanged;
		Subscription m_pluginsChanged;
		Subscription m_presetsChanged;
		Subscription m_pluginChanged;
		Subscription m_historyChanged;
		Subscription m_automationPlays; // automation.values
		Subscription m_editorOpened;
		Subscription m_editorClosed;
		Subscription m_jobFinished;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
	};
}
