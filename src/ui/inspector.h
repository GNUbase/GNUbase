// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/clickpatterneditor.h"
#include "ui/controllernames.h"
#include "ui/devicepanels.h"
#include "ui/enginebinding.h"
#include "ui/extensionchoices.h"
#include "ui/instrumentchoices.h"
#include "ui/mixer.h"

#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <bitset>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Rml
{
	class Element;
}

namespace gnubase::ui
{
	class InsertRack;
	class StringTable;
}

// The project window's inspector (#89, reference manual pp. 76-79, 167-188): docs/features/inspector.md describes it.
namespace gnubase::ui
{
	// Fills an element with the inspector of a track: its name (<textdisplay class="inspector-name">) above the
	// sections of the set "inspector" (docs/features/docking.md): basics (mute, solo, record, monitor and freeze
	// buttons, and volume and pan value fields), routing (input and output drop-down lists, and a MIDI track's device,
	// bank and program by the user setting midi.devices, and a MIDI or instrument track's input transformer: Off,
	// Project, Track and, while it is on, Open Panel...), MIDI modifiers (MIDI and instrument tracks: bypass, value
	// fields and the random generators' and ranges' targets), MIDI inserts and sends (MIDI and instrument tracks: their
	// slots' effects and control panels), note expression (MIDI and instrument tracks: bypass, input assignments, MIDI
	// Learn and ranges), quick controls (#195: R, W and QC Learn Mode, a row per slot with the parameter assigned to it
	// and its value, and the section header's context menu), Arranger Track (the arranger track: its chain
	// and events lists and jump mode, see
	// showArranger), inserts (the channel's plugin slots) and notepad (the channel's
	// notes in a <textarea>). A click on a section's header closes or opens it (.collapsed); what a track doesn't have
	// gets the class unavailable. The controls send engine commands. The element has the class empty without a track.
	// Beside the name, Edit Channel Settings (button.inspector-edit) runs editChannel with the track, for tracks with a
	// channel. Use it on the UI thread; the binding must outlive it.
	class Inspector final : private Rml::EventListener
	{
	public:
		// editChannel opens a track's channel settings, setupArticulations the articulation map setup (#175),
		// openInputTransformer the project input transformer (project) or the track's (#966), openArranger the
		// arranger editor (Open Arranger Editor on the Arranger Track section), openPanner the panner's window for a
		// channel (a double click on the Surround Pan section's panner miniature, reference manual p. 815), and
		// openConverter the format converter's panel (a double click on its name in the panner's place, pp. 833-835).
		Inspector(EngineBinding& binding, const StringTable& strings, Rml::Element& root,
			std::function<void(uint64_t track)> editChannel = {},
			std::function<void(uint64_t track)> setupArticulations = {},
			std::function<void(uint64_t track, bool project)> openInputTransformer = {},
			std::function<void()> openArranger = {}, std::function<void(uint64_t channel)> openPanner = {},
			std::function<void(uint64_t channel)> openConverter = {});
		~Inspector() override;
		Inspector(const Inspector&) = delete;
		Inspector& operator=(const Inspector&) = delete;
		Inspector(Inspector&&) = delete;
		Inspector& operator=(Inspector&&) = delete;

		// Shows the first of the tracks (none when it is empty) of the project as project.get returned it, the loads-th
		// answer, which the binding handed on as EngineBinding::handed() returned read; call it once per step, it does
		// nothing while neither changed. The Track Versions section works on every one of the tracks that has versions.
		// The project must stay until the next call.
		void update(const std::vector<uint64_t>& tracks, const engine::Json& project, uint64_t loads, uint64_t read);

		// What Load (save false) and Save Input Assignment of the Note Expression section's Show Additional Functions
		// run for the track shown (reference manual p. 1304): asking for the file, then noteExpression.loadInputs or
		// noteExpression.saveInputs.
		void setInputAssignmentFile(std::function<void(uint64_t track, bool save)> choose)
		{
			m_inputAssignmentFile = std::move(choose);
		}

		// What the basics section's Freeze Channel button (reference manual pp. 220, 991-993) runs for the track
		// shown, the active one of the selected tracks (p. 220): opens the freeze or unfreeze options.
		void setFreezeChannel(std::function<void(uint64_t track)> freeze) { m_freezeChannel = std::move(freeze); }
		// What Open Device Panels of the Device Panel section (reference manual p. 1116) runs with the device's name
		// and the panel to show (empty for the one its window shows now).
		void setOpenDevicePanel(std::function<void(const std::string& device, const std::string& panel)> open)
		{
			m_openDevicePanel = std::move(open);
		}
		// What a choice in an audio track's Select Extension (reference manual pp. 706-707) runs: with a plugin's id,
		// "" for No Extension or g_permanentExtension for Make Extension Permanent.
		void setExtension(std::function<void(uint64_t track, const std::string& choice)> choose)
		{
			m_chooseExtension = std::move(choose);
		}
		// What Edit Instrument beside an instrument track's instrument runs: opens the panel of the channel's.
		void setEditInstrument(std::function<void(uint64_t channel)> edit) { m_editInstrument = std::move(edit); }
		// What the modulation connections of effects' control panels open (reference manual pp. 1073-1074).
		void setModulatorActions(ModulatorActions actions);
		// What Remote Control Editor in a loaded slot's context menu (reference manual p. 1083) opens: the editor's
		// window with the plug-in in the slot.
		void setRemoteControlEditor(std::function<void(uint64_t slot)> open);
		// Opens Add Effect Track to Send for the selected tracks, in the element's window.
		void setAddEffectTrack(std::function<void(Rml::Element&, const std::vector<uint64_t>&, int)> add)
		{
			m_addEffectTrack = std::move(add);
		}
		// What the Quick Controls section's Show Automated QC Assignments runs (reference manual pp. 1012-1013): shows
		// the automation tracks of the targets (as automation lanes name them) on the track.
		void setShowAutomation(std::function<void(uint64_t track, const std::vector<engine::Json>& targets)> show)
		{
			m_showAutomation = std::move(show);
		}

		// The track and channel the inspector shows, 0 without them, and whether the track hosts an instrument: what a
		// media rack item dropped on the inspector changes (reference manual pp. 769-770, 802-803).
		uint64_t shownTrack() const { return m_track; }
		uint64_t shownChannel() const
		{
			return m_channel.is_object() ? m_channel.value("id", uint64_t{0}) : uint64_t{0};
		}
		bool shownInstrumentTrack() const { return m_trackType == "instrument" || m_trackType == "rackInstrument"; }

	private:
		void ProcessEvent(Rml::Event& event) override;
		void show();
		void showSends();
		// The volume, the pan and the mute button, as the automation plays them if it does.
		void showLevels();
		// The Basics section's Read and Write Automation of the track shown, and a click on one of them.
		void showAutomation(const engine::Json& track);
		void switchAutomation(const Rml::Element& button);
		// What the last automation.values moved.
		void showPlaying();
		void showChannelStrip(const engine::Json& channel);
		void changeChannelStrip(Rml::Element& control, const Rml::Event& event);
		// The Surround Pan section's panner miniature (reference manual p. 820), where the channel has the surround
		// panner, and the converter's name where that stands in its place (pp. 831-835).
		void showPanner();
		// Checks the Channel Panner submenu's entry of the choice the channel has, before the menu opens (pp. 831-833).
		void checkPannerMenu();
		// What a drag in the panner miniature changed.
		void changePanner(const Rml::Event& event);
		// A click on the panner miniature's speaker button (p. 829): solo, mute or disable that speaker.
		void clickSpeaker(Rml::Element& button, const Rml::Event& event);
		void changeSend(Rml::Element& control, const Rml::Event& event);
		void setSend(
			uint64_t channel, int number, const std::string& field, const engine::Json& value, int gesture = 0);
		void change(Rml::Element& control, const Rml::Event& event);
		// The MIDI Modifiers section (pp. 1099-1102): shows the channel's modifiers, and sends a control's change
		// (channel.set modifiers).
		void showModifiers(const engine::Json& modifiers);
		void changeModifier(const std::string& control, const Rml::Event& event);
		// The MIDI Inserts and MIDI Sends sections (pp. 1104-1106): show a section's slots, their effects and their
		// control panels, and send a control's change (channel.set midiInserts and midiSends).
		void showMidiEffects(const std::string& section, const engine::Json& rack);
		void changeMidiEffect(const std::string& control, const Rml::Event& event);
		void dropOnEffect(Rml::Event& event);
		// A MIDI effect parameter's context menu (p. 1009): what its Add to Quick Controls items add.
		void setMidiParameterMenu(const Rml::Element& target);
		// Assign to Modulator (reference manual p. 1072) in the context menu of the control pressed.
		void showModulatorMenu(const Rml::Element& pressed);
		bool hasAudio() const; // the shown channel, so that its track can have modulators
		// The Note Expression section (pp. 1300-1302): shows the channel's noteExpression with the expression selected
		// (m_expression) in Parameter Details, and sends a change of that one's input (noteExpression.set).
		void showNoteExpression(const engine::Json& setup);
		// The Quick Controls section (pp. 1007-1010, #195): shows the track's quick control slots (m_quickControls, as
		// quickControl.list returns them) with the parameters to assign (m_quickParameters, as parameter.list returns
		// them), and sends a slot's assignment (quickControl.assign) or value change (quickControlStep).
		void showQuickControls();
		void changeQuickControl(const std::string& name, Rml::Element& control, const Rml::Event& event);
		// The Presets submenu of the section header's context menu (pp. 1011, 244): the user's presets
		// (quickControl.presets) to load, Save Preset, Rename and Remove.
		void readQuickPresets();
		// A Ctrl+click on a slot's assignment list opens the selector of all automatable parameters instead (p. 1012):
		// No Parameter, the track's channel's, and the Mixer folder with every other track's, which their
		// parameter.list answers fill; a click on one assigns it to the slot (quickControl.assign, target.track).
		void openQuickTargets(int slot, Rml::Element& list);
		// Save Preset and Rename ask for the name in quick-control-preset.rml: renaming the preset named renaming, or
		// saving the track's assignments when it is empty.
		void openQuickPresetDialog(const std::string& renaming);
		void closedQuickPresetDialog(Rml::Event& event);
		// The Follow Chord Track dialog (follow-chord-track.rml, reference manual p. 1341), which asks what the track's
		// notes were played over the first time a mode is chosen for it.
		void openFollowDialog(const std::string& mode);
		void closedFollowDialog(Rml::Event& event);
		// The automation lanes of the assigned slots' parameters, for the section's R and W (p. 1007): each slot's
		// track and target as automation lanes name them, with its lane from the project or null.
		struct QuickLane
		{
			uint64_t track = 0;
			engine::Json target;
			const engine::Json* lane = nullptr;
		};
		std::vector<QuickLane> quickLanes() const;
		void sendQuickAutomation(bool write, bool on);
		void showAutomatedQuickControls(); // Show Automated QC Assignments (pp. 1012-1013)
		// QC Learn Mode (p. 1009): the parameter touched (automation.touched's first) goes into the selected slot.
		void learnQuickControl(const engine::Json& touched);
		// Input without the controllers of ui.hiddenControllers (#2120).
		void hideControllers(const engine::Json& hidden);
		void sendExpressionInput(engine::Json change);
		// Turns MIDI Learn on or off, listening to the MIDI inputs (midi.activityListen) while it is on.
		void learn(bool on);
		// Takes the MIDI inputs that aren't among all MIDI inputs, which MIDI Learn leaves out, from midi.ports.
		void readPorts(const engine::Json& ports);
		// Visible, connected output ports, retaining an unavailable selected port in the list.
		void addOutputPorts(widgets::Options& choices, const std::string& selected) const;
		void changeMidiOutput(const std::string& value);
		// The Arranger Track section (pp. 405, 410-411): a row per step of the active chain and per arranger event,
		// each with its arrow, the one playing .current, and the jump mode. A step's name is a disabled textdisplay
		// that Alt and a double click open (p. 405).
		void showArranger();
		// The Signature Track Inspector (pp. 183, 321): a row per time signature event with its bar, its signature
		// and the click pattern it clicks, whose double click opens the Click Pattern Editor on the event's own
		// pattern. The click patterns are not undo steps of their own until an edit gives the event one.
		void showSignatureEvents();
		void openSignaturePattern(int64_t bar);
		// The open Click Pattern Editor takes the event's accents again, or closes when the event went or changed its
		// signature.
		void syncSignaturePattern();
		// A double-clicked bar or signature of a time signature event (pp. 183-184): signature.set moves the event or
		// changes its signature, keeping its click pattern. The first event stays at the first bar.
		void changeSignatureEvent(Rml::Element& control, const std::string& name, const std::string& value);
		// The pointer over a step of the Current Arranger Chain list: a drag with Alt (Opt) copies the steps
		// (reference manual p. 410), not on a step's buttons, where a press runs a command. The style sheets choose
		// the pointer by the element's pointer attribute, which this names (docs/features/pointers.md).
		void showStepPointer(const Rml::Event& event);
		// Sends a step's repeats or repeat mode typed or chosen in the Current Arranger Chain list (arranger.setChain).
		void changeStep(Rml::Element& control, const std::string& name, const std::string& value);
		void followArranger(const engine::Json& status); // transport.get's or transport.changed's arranger
		void readArrangerPlaying();                      // transport.get, into followArranger
		// The Track Versions section (pp. 231-232): the active version's name and ID, and the list of them all.
		void showVersions(const engine::Json& track);
		// The selected tracks that have versions: a version command lists only those, since the engine refuses one
		// that names a track without any.
		std::vector<uint64_t> versioned() const;
		// The Layered Instrument section (#1854, docs/features/layered-instruments.md) of a layered instrument's
		// folder, source and layers: a block per layer with its key and velocity range and its transposition; and for
		// instrument tracks the button that makes one of the selected tracks.
		void showLayers();
		void createLayered();
		// Lets a MIDI channel (1 to 16) pass the filter of the layer a track is, or not.
		void toggleLayerChannel(uint64_t track, int channel);
		void changeLayer(const std::string& control, const Rml::Event& event);
		// A version command on every selected track that has versions, one undo step.
		void versionCommand(const char* command);
		// Shows the MIDI inserts' divider at a place, 0 above the first slot to 4 below the last.
		void showDivider(int gap);
		// A drag of the divider: it follows the mouse, and its end sends where it went (channel.set midiInserts).
		void dragDivider(Rml::Element& target, const Rml::Event& event);
		void saveNotes();
		// Sends a change of the channel (channel.set).
		void sendChannel(engine::Json parameters);
		// Sends one channel choice as a step, keeping its values by channel in the binding's shown record. commands
		// may instead name every selected channel for Shift+Alt MIDI input, still one undo step.
		void sendChannelChoice(engine::Json parameters, engine::Json commands = engine::Json::array());
		// What a command does when it is done: if it was refused, the next update shows the channel again.
		std::function<void(const engine::Result&)> whenRefused();
		// Sends a control's change as a step of its gesture (EngineBinding::sendStep) under key, with the value
		// that the control shows (shown), which the binding keeps with the step's record. Once the last step is
		// answered, refused or not, the next update shows the channel again.
		void sendFieldStep(
			int gesture, const std::string& key, float shown, std::string description, engine::Json commands);
		// The same for a choice's structured shown record, also used by sendFieldStep after formatting its number.
		void sendControlStep(int gesture, const std::string& key, const engine::Json& shown, std::string description,
			engine::Json commands);
		// What a value field shows for the project's value: while the project is older than the field's own steps for
		// that channel (#716), the value that the field sent last for it instead, also after another track showed in
		// the same field meanwhile (#1421).
		std::string fieldValue(const std::string& key, std::string value) const;
		// Ends what is being edited without taking it, such as notes being typed.
		void dropEdits();
		// Reads the open in-place editors into m_inPlace (editor.inPlace).
		void readInPlace();
		// Drops the step or arranger event pressed in the Arranger Track section's lists where the button went up:
		// steps dragged move, with Alt copy, and events go into the chain (reference manual pp. 409-410), as do
		// arranger events dragged from the lane (g_arrangerDrop, p. 409).
		void dropOnChain(Rml::Event& event);
		// Takes the colorize settings among values (settings.changed's, or one settings.get answer's) and shows them.
		void readColorSettings(const engine::Json& values);

		EngineBinding& m_binding;
		const StringTable& m_strings;
		const std::string m_stepOwner; // begins the whats of its steps (EngineBinding::stepOwner)
		ControllerNames m_names;       // the names of MIDI controllers, which Note Expression shows (#1870)
		Rml::ObserverPtr<Rml::Element> m_root;
		const std::string m_arrangerDrop; // custom event names, constructed before teardown removes the listener
		const std::string m_chordDrop;
		std::function<void(uint64_t track)> m_editChannel;
		std::function<void(uint64_t channel)> m_openPanner;
		std::function<void(uint64_t channel)> m_openConverter;
		std::function<void(uint64_t track)> m_setupArticulations;
		std::function<void(uint64_t track, bool project)> m_openInputTransformer;
		std::function<void()> m_openArranger;
		std::function<void(uint64_t track, bool save)> m_inputAssignmentFile;
		std::function<void(uint64_t track)> m_freezeChannel;
		std::function<void(const std::string& device, const std::string& panel)> m_openDevicePanel;
		std::function<void(uint64_t channel)> m_editInstrument;
		std::function<void(Rml::Element&, const std::vector<uint64_t>&, int)> m_addEffectTrack;
		double m_defaultSendLevel = 0.0;
		bool m_sendLevelKnown = false;
		uint64_t m_sendChannel = 0;
		int m_sendNumber = 0;
		bool m_sendPre = false; // the explicit position named by the open context menu
		std::vector<uint64_t> m_sendTracks;
		uint64_t m_track = 0;
		std::string m_trackType;          // the track's, as track.add names it
		std::vector<uint64_t> m_selected; // the tracks the inspector shows, the first one's details
		uint64_t m_loads = 0;
		uint64_t m_read = 0;
		const engine::Json* m_project = nullptr;            // update's
		engine::Json m_devices = engine::Json::object();    // the user setting midi.devices
		engine::Json m_channel;                             // the track's, null without one
		engine::Json m_midiEffects = engine::Json::array(); // midiEffect.list's
		void requestMidiEffects();
		bool m_showing = false;  // while show sets the controls, whose changes aren't the user's
		bool m_dropping = false; // while dropEdits ends edits, which then aren't taken
		SoloHold m_soloHold;
		bool m_stale = false;                 // a change was refused: show again
		int m_dividerTo = -1;                 // while the divider is dragged, where it goes
		engine::Json m_dividerChannel;        // and the id of the channel whose divider it is
		Subscription m_reset;                 // project.reset
		Subscription m_devicesChanged;        // settings.changed with midi.devices or ui.hiddenControllers
		bool m_devicesKnown = false;          // settings.changed came before settings.get's answer
		std::bitset<128> m_hiddenControllers; // the user setting ui.hiddenControllers
		bool m_hiddenKnown = false;
		// Colorize Tracks and Folder Tracks (reference manual pp. 1621-1622): the user settings ui.colorizeTracks,
		// ui.colorizeFolderTracks and ui.colorStrength, as the track list's rows have them.
		bool m_colorizeTracks = false;
		bool m_colorizeFolders = false;
		int64_t m_colorStrength = 50;
		std::set<uint64_t> m_inPlace;  // the tracks whose in-place editors are open (#131)
		Subscription m_inPlaceChanged; // editor.changed of in-place editors
		Subscription m_historyChanged; // history.changed, for m_inPlace
		engine::Json m_arranger;       // the last arranger.changed, which arranger.setMode sends without a project read
		uint64_t m_arrangerHanded = 0; // when it was handed on (EngineBinding::handed)
		engine::Json m_arrangerPlaying = engine::Json::object(); // transport.changed's arranger
		Subscription m_arrangerChanged;
		engine::Json m_arrangerChain = engine::Json::object(); // the active chain's id and steps, as the list shows
		Rml::ObserverPtr<Rml::Element> m_stepMenu;             // the chain list's context menu
		Rml::ObserverPtr<Rml::Element> m_retrospectiveMenu;    // Retrospective Recording's pop-up menu
		uint64_t m_retrospectiveOpened =
			0; // how often it opened: midi.getRetrospective answers of earlier ones go unused
		Rml::ObserverPtr<Rml::Element> m_expressionMenu; // Note Expression's Show Additional Functions
		int m_touchedStep = -1;                          // the step right-clicked, for Remove Touched
		std::vector<int> m_selectedSteps; // the steps selected, by index, for Remove Selected; a chain edit clears them
		int m_stepAnchor = -1;            // the step clicked last, where Shift selects from
		// A step or an arranger event pressed in the lists, which a release over the chain list drops there.
		std::optional<int> m_stepPressed;
		std::optional<uint64_t> m_eventPressed;
		// The element in the Arranger Chain list whose pointer attribute is set, and the document that hears the
		// keys going down and up anywhere in the window while the mouse rests.
		Rml::ObserverPtr<Rml::Element> m_pointerStep;
		Rml::ObserverPtr<Rml::Element> m_keyDocument;
		Subscription m_transportChanged;
		size_t m_expression = 0; // the Note Expression section's expression selected, by plugin::NoteExpression
		bool m_learning = false; // its MIDI Learn is on
		engine::Json m_quickControls = engine::Json::array();   // quickControl.list's slots of the track shown
		engine::Json m_quickParameters = engine::Json::array(); // parameter.list's parameters of its channel
		uint64_t m_quickTrack = 0;                  // the track m_quickControls and m_quickParameters were asked for
		uint64_t m_quickLoads = 0;                  // the project read they were asked at
		Rml::ObserverPtr<Rml::Element> m_quickMenu; // the Quick Controls section header's context menu
		Rml::ObserverPtr<Rml::Element> m_quickTargetMenu;   // the selector openQuickTargets fills
		int m_quickTargetSlot = 0;                          // the slot it assigns
		Rml::ObserverPtr<Rml::Element> m_quickPresetDialog; // quick-control-preset.rml while it is open
		Rml::ObserverPtr<Rml::Element> m_followDialog;      // follow-chord-track.rml while it is open
		uint64_t m_followTrack = 0;                         // the track it is for
		std::string m_followMode;                           // and the mode chosen
		bool m_followSynced = false;                        // the track shown has chords its notes were played over
		bool m_noteTrack = false;                           // and is a MIDI or instrument track, no audio track
		std::string m_quickRenaming;                        // the preset it renames, empty when it saves one
		bool m_quickLearning = false;                       // QC Learn Mode is on
		int m_quickLearnSlot = -1;                          // the slot it assigns, -1 before one is selected
		engine::Json m_quickLearned;                        // the target it assigned last, since the slot was selected
		std::function<void(uint64_t, const std::vector<engine::Json>&)> m_showAutomation;
		std::function<void(uint64_t slot)> m_openRemoteControlEditor;
		Rml::ObserverPtr<Rml::Element> m_sendMenu;
		Rml::ObserverPtr<Rml::Element> m_pannerMenu; // the Surround Pan section's, the Channel Panner submenu in it
		bool m_onlyUsed = false;                     // its Show only used Expressions is on (#2120)
		std::set<std::string> m_usedExpressions;     // the expressions the track's notes have points of
		Subscription m_activity;                     // midi.activity, for MIDI Learn
		std::set<std::string> m_notInAllInputs; // "backend id" of the MIDI inputs that aren't among all MIDI inputs
		// The visible MIDI inputs, by midi.portSettings key, with the names they show as, for a track's MIDI input
		// (#641); asked for once a MIDI or instrument track shows.
		std::vector<std::pair<std::string, std::string>> m_inputPorts;
		widgets::Options m_outputPorts;
		bool m_portsAsked = false;
		// Shift+Alt held at the latest press or key, with which a MIDI input goes to all selected tracks (p. 348).
		bool m_shiftAlt = false;
		Subscription m_portsChanged;        // midi.changed, for them
		Subscription m_quickPresetsChanged; // quickControl.presetsChanged, for the Presets submenu
		Subscription m_quickTouchedEvent;   // automation.touched, for QC Learn Mode
		Subscription m_automationPlays;     // automation.values
		// The Signature Track section's click patterns (pp. 183, 321): the project's patterns per signature, and the
		// editor that edits one event's own pattern.
		engine::Json m_metronomeEvent; // the last metronome.changed, which brings no project read
		uint64_t m_metronomeHanded = 0;
		engine::metronome::MetronomeSettings m_metronome;
		Subscription m_metronomeChanged;
		ClickPatternEditor m_clickEditor{m_binding, m_strings};
		std::string m_signatureRows; // the Signature Track section's rows, rebuilt only when they change
		std::unique_ptr<InsertRack> m_insertRack;
		Rml::ObserverPtr<Rml::Element> m_parameterMenu;                  // of the controls that modulators move
		std::vector<Rml::ObserverPtr<Rml::Element>> m_modulatedControls; // those controls
		std::unique_ptr<ModulatorMenu> m_modulatorMenu;                  // in m_parameterMenu
		std::unique_ptr<ModulatorMenu> m_sendModulatorMenu;              // in m_sendMenu
		DevicePanels m_devicePanels{m_binding, m_strings, [this](const std::string& device, const std::string& panel)
			{
				if (m_openDevicePanel)
					m_openDevicePanel(device, panel);
			}};
		InstrumentChoices m_instruments{m_binding, [this] { m_stale = true; }}; // an instrument track's lists
		ExtensionChoices m_extensions{m_binding, [this] { m_stale = true; }};   // an audio track's Select Extension
		std::function<void(uint64_t track, const std::string& choice)> m_chooseExtension;
		std::set<uint64_t> m_writing; // the automation lanes write passes run on (automation.writing)
		std::vector<Subscription> m_writingChanged;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
	};
}
