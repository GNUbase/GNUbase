// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audio/meters.h"
#include "engine/document/document.h"
#include "engine/engine.h"
#include "ui/devicepanels.h"
#include "ui/enginebinding.h"
#include "ui/meterpanel.h"
#include "ui/mixersnapshots.h"
#include "ui/modulation.h"
#include "ui/stringtable.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Rml
{
	class Element;
}

// The mixer (#106): the lower zone's mixer and the mixer windows. docs/features/mixer-window.md describes it.
namespace gnubase::ui
{
	class Docking;
	class InsertRack;
	class Mixer;
	class MixerLink;
	class StringTable;
	class TransportControls;

	// A channel as the mixer shows it, from project.get: an input bus, a track's channel or an output bus.
	struct MixerChannel
	{
		uint64_t id = 0;    // the channel's or the bus's
		uint64_t track = 0; // 0 for busses
		std::string type;   // as mixer.set names channel types: input, audio, instrument, midi, group, effect, output
		std::string name;
		const engine::Json* channel = nullptr; // the channel's JSON in the project, null for busses
		std::string picture;                   // the track's
		engine::Json pictureSettings = {};     // the track's pictureSettings (rotation, zoom, pan, intensity)
		std::string color;                     // the track's, "#rrggbb", or empty for the theme's
		double volume = 0.0;                   // a bus's fader, in dB
		bool frozen = false;                   // the track's, while it plays its freeze file
		bool writeAutomation = false;          // the track's W (track.set's writeAutomation)
		bool trimAutomation = false;           // the track's trim mode (track.set's trimAutomation)
		const engine::Json* bus = nullptr;     // the bus's JSON in the project, null for track channels
	};

	// The channel.set parameters of a click on a channel's solo button (reference manual p. 466), from the channel's
	// JSON: solo on or off, exclusive turns the other channels' solo off as it goes on, defeat switches solo defeat
	// instead. The mixer, the track list and the inspector use it.
	engine::Json soloClick(const engine::Json& channel, bool exclusive, bool defeat);

	// Whether any of the project's channels has the state, mute, solo (solo defeat too) or listen, or any folder
	// without a group channel its own mute or solo (#2745): what the Deactivate All buttons show (reference manual
	// pp. 58, 447).
	bool anyChannelHas(const engine::Json& project, const std::string& state);

	// Whether any automation lane, track or bus of the project reads (what is "read") or writes ("write") automation:
	// what the Read and Write for All Tracks buttons of the toolbars show (reference manual p. 871).
	bool anyAutomation(const engine::Json& project, const std::string& what);

	// Whether the audio of channel from reaches channel to through outputs, sends and the tracks that record a channel
	// or plugins' side-chain inputs (engine::routingLoops): a channel can't play into one whose audio comes back to it.
	// The mixer's send destination and input lists and the inspector's output and input lists leave such channels out.
	bool routesTo(const engine::Json& project, uint64_t from, uint64_t to);

	// Whether MIDI can play into a track: an instrument track or a rack return, but not a return that plays a further
	// output of another instrument. The lists of MIDI outputs offer these.
	bool takesNotes(const engine::Json& project, const engine::Json& track);

	// Where the channel of a track of the type can play: output busses, group and effect channels whose audio doesn't
	// come back to it (routesTo), or for MIDI tracks the instrument channels, as in the add track dialog; and where an
	// audio track records from: the input busses, and the output busses and group and effect channels whose audio
	// doesn't come back to it. The inspector's and the mixer's routing lists (reference manual pp. 471-473). An audio
	// channel can also play into side-chain inputs (sideChainChoices).
	widgets::Options outputChoices(const engine::Json& project, const std::string& type, uint64_t channel);
	// The same with the fixed entries from the string table, as the mixer strips and the channel settings window list
	// them (#52).
	widgets::Options outputChoices(
		const engine::Json& project, const std::string& type, uint64_t channel, const StringTable& strings);
	// A mono track can also take one channel of a stereo or surround input bus (p. 472): "Stereo In - Left".
	widgets::Options inputChoices(const engine::Json& project, uint64_t channel);
	widgets::Options inputChoices(const engine::Json& project, uint64_t channel, const StringTable& strings);
	// outputChoices' value for where a send or direct route (project.get's JSON) goes, the destination's id or for
	// another side-chain input of a plugin than its first "id:input" (#74), and such a value as channel.set's
	// destination and sideChainInput.
	std::string routeChoice(const engine::Json& route);
	engine::Json routeFields(const std::string& choice);
	// The same for a channel's output, and as the parameters of channel.set that route it there.
	std::string outputChoice(const engine::Json& channel);
	engine::Json outputRoute(const std::string& choice);
	// inputChoices' value for what a channel (project.get's JSON) records from, the input's id or for one channel of a
	// bus "id:channel", and such a value as channel.set's input and inputChannel.
	std::string inputChoice(const engine::Json& channel);
	engine::Json inputRoute(const std::string& choice);

	// Adds the plugins whose side-chain input an audio channel can play or send into (#74, reference manual pp. 559,
	// 997), as routeChoice values of their slot's id or their hosted instrument's channel's: those with side-chaining
	// switched on, or with a source or a route already, on channels whose audio doesn't come back to it. A loaded
	// plugin with several side-chain inputs has an entry for each.
	void addSideChainChoices(widgets::Options& choices, const engine::Json& project, uint64_t channel);
	void addSideChainChoices(
		widgets::Options& choices, const engine::Json& project, uint64_t channel, const StringTable& strings);

	// The MIDI output ports of a midi.ports answer, as a chooser of them lists them (the inspector's Output
	// routing, the drum sound list's and the Drum Map Setup's Output): each visible, present output port with its
	// key (backend/out/id) and the name it shows as. selected, when it isn't among them, is added last as
	// unavailable, as the inspector's chooser does.
	widgets::Options midiOutputPortChoices(const engine::Json& ports, const std::string& selected);

	// The choices of a drum sound's Output pop-up (p. 1238): Default for the track's output, the instrument tracks
	// by their channel as a decimal id, as the Output Routing chooser lists them, and the MIDI output ports as
	// midiOutputPortChoices does. selected, when it is in neither list, is added last as unavailable. The fixed
	// entries take their text from strings.
	widgets::Options soundOutputChoices(const engine::Json& project, const engine::Json& ports,
		const std::string& selected, const StringTable& strings);

	// Click and hold on a solo button switches solo defeat, as Alt-click does (p. 466): a view tells it where the mouse
	// went down, and asks at the click on a solo button (control="solo") whether the press there was that long.
	class SoloHold
	{
	public:
		static constexpr double g_seconds = 0.5;

		void pressed(Rml::Element* target);
		bool held(const Rml::Element& button) const;

	private:
		Rml::ObserverPtr<Rml::Element> m_button; // the solo button pressed
		double m_at = 0.0;                       // RmlUi's clock at the press
	};

	// Every channel of a project in the mixer's order: the input busses, the tracks' channels from top to bottom, then
	// the output busses.
	std::vector<MixerChannel> mixerChannels(const engine::Json& project);

	struct PannerSource;

	// Where a mixer shows: in the project window's lower zone, in a mixer window, or in the channel settings window
	// (#112, docs/features/channel-settings.md), which shows one channel with all its sections.
	enum class MixerKind : uint8_t
	{
		LowerZone,
		Window,
		ChannelSettings,
	};

	// What a mixer asks the app to do; each may be empty.
	struct MixerActions
	{
		// A double click on a channel's picture section: open the Track Pictures Browser for its track's picture, or
		// with Shift held for the tracks of all selected channels, in the window of the element.
		std::function<void(const Rml::Element& from, const std::vector<uint64_t>& tracks)> choosePicture;
		// Edit Channel Settings (reference manual p. 500): open the channel settings window for the track's channel.
		std::function<void(uint64_t track)> editChannel;
		// A double click on a strip's panner miniature (reference manual p. 815): open the panner's window for the
		// channel, a send or a cue send.
		std::function<void(const PannerSource& source)> openPanner;
		// Remote Control Editor in a loaded slot's context menu (reference manual p. 1083): opens its window with
		// the plug-in in the slot.
		std::function<void(uint64_t slot)> openRemoteControlEditor;
		// Add Effect Track to Send (p. 554): the add track dialog for an effect track that the send goes to, in the
		// window of the element.
		std::function<void(Rml::Element& from, uint64_t track, int send)> addEffectTrack;
		// Freeze Channel on a strip (reference manual pp. 220, 991-993): opens the freeze or unfreeze options for the
		// strip's track, in the window of the element.
		std::function<void(Rml::Element& from, uint64_t track)> freezeChannel;
		// Open Device Panels in the Device Panel section (reference manual p. 1116), with the device's name and the
		// panel to show (empty for the one its window shows now).
		std::function<void(const std::string& device, const std::string& panel)> openDevicePanel;
		// The Functions menu's Open Audio Connections (reference manual p. 462), in the window of the element.
		std::function<void(const Rml::Element& from)> openAudioConnections;
		// The Functions menu's Save Selected Channels and Load Selected Channels (reference manual pp. 462-463): the
		// app shows the file dialog in the window of the element; done gets the file the user chose, or an empty path
		// when the dialog was cancelled or failed.
		std::function<void(const Rml::Element& from, bool save, std::function<void(const std::string& path)> done)>
			chooseChannelsFile;
		// Show Automated QC Assignments on the Quick Controls section's header menu (reference manual pp. 1012-1013):
		// shows the automation tracks of the targets on the track in the project window.
		std::function<void(uint64_t track, const std::vector<engine::Json>& targets)> showAutomation;
		// The user selected channels in a lower zone's or a window's mixer: the tracks of all that are selected now,
		// empty when the click deselected everything. Not called while only busses are selected, which have no track.
		std::function<void(const Mixer& from, const std::vector<uint64_t>& tracks)> selected;
		// The channel settings window went to another track's channel by itself (previous, next, Go to Output).
		std::function<void(uint64_t track)> wentTo;
		// What the modulation connections of effects' control panels open (reference manual pp. 1073-1074).
		ModulatorActions modulators;
		// The snapshots' recall settings, which every mixer shares (MixerSnapshots); null: the mixer keeps settings of
		// its own.
		std::shared_ptr<engine::Json> snapshotRecall;
		// Recalls a snapshot with mixer.recallSnapshot's parameters, in the window of the element: the app warns first
		// when the recall might delete plug-in automation (reference manual p. 454). Empty: sent at once.
		std::function<void(const Rml::Element& from, engine::Json parameters)> recallSnapshot;
		// The linked mixer windows (Link Mixer Windows, reference manual p. 462): the windows' mixers scroll one
		// after another. Null: each scrolls on its own.
		std::shared_ptr<MixerLink> link;
	};

	// Fills an element with a mixer: a toolbar and the fader section, a strip per channel that the mixer shows, which
	// follows the project whichever client changes it. view is the mixer's name in mixer.get and mixer.set (lower,
	// window1 to window4), which keep what it hides: the toolbar's channel type filter (#mixer-filter-menu) and
	// visibility agents (#mixer-agents-menu) change it, and in a window the Visibility tab of the left zone, which
	// showVisibility fills. Find Track/Channel (#mixer-find, its selector #mixer-find-menu) shows and selects a
	// channel. A strip (.mixer-channel, with the channel's id in channel and its type in type) is selected with a
	// click, Ctrl/Cmd-click or Shift-click (.selected), and its context menu (#mixer-channel-menu) moves the selected
	// channels; dragging a selected channel's name drags them all, with the drop line (.mixer-drop-line) at the
	// position they go. Each strip is a container of the docking system's
	// set of sections "channel": the picture, the notepad and the fader, which the Set up Window Layout pane
	// (#mixer-layout-pane) shows, hides and reorders. A channel name dragged onto another channel moves its track there
	// with track.move; busses keep their places. Each strip of a track's channel has Edit Channel Settings
	// (button.mixer-edit), and its sends' destination lists Add Effect Track to Send. A strip of an audio or
	// instrument track has Freeze Channel (button.toggle.freeze, .checked while the track is frozen, reference manual
	// pp. 220, 991-993), which runs the mixer actions' freezeChannel with its track. An audio channel's strip has its
	// meter next to the fader (.mixer-meter, a <meter> per audio channel with the peak since the last frame and its
	// peak mark, read once a frame through the meter reader) and its peak level under it
	// (.mixer-peak, reference manual p. 468), which a click resets, every channel's (meter.reset channels). A bus's
	// strip has a fader too (reference manual p. 440), which sends bus.set, and its bus's meter with a clipping
	// indicator over it (.mixer-clip, p. 468).
	//
	// As the channel settings window's (MixerKind::ChannelSettings, view unused) it shows one track's channel, with the
	// pre section, the equalizer, the strip, the sends and the fader shown by default, and a toolbar of its own: Go to
	// Previous and Next Mixer Channel (#settings-previous, #settings-next), the channel's name (.settings-name), Go to
	// Output (#settings-output) and the Functions menu (#settings-functions-menu) with Copy and Paste Channel Settings
	// and Follow Edit Buttons or Selection Changes. Use it on the UI thread; the binding, the meter reader and the
	// docking system must outlive it.
	class Mixer final : private Rml::EventListener
	{
		friend class MixerLink;

	public:
		Mixer(EngineBinding& binding, const StringTable& strings, MeterReader& meters, Docking& docking,
			Rml::Element& root, std::string view, MixerKind kind, MixerActions actions);
		~Mixer() override;
		Mixer(const Mixer&) = delete;
		Mixer& operator=(const Mixer&) = delete;
		Mixer(Mixer&&) = delete;
		Mixer& operator=(Mixer&&) = delete;

		// Fills an element with the Visibility tab (reference manual p. 442): a check box per channel of the project,
		// checked while the mixer shows it, and Sync Visibility of Project and Mixer (#mixer-visibility-sync, .checked
		// while the track visibility's sync is this mixer, docs/features/track-visibility.md). It shows nothing more
		// once the element goes.
		void showVisibility(Rml::Element& element);
		// Fills an element with the Snapshots tab (MixerSnapshots::showTab, reference manual p. 444).
		void showSnapshots(Rml::Element& element);
		// Fills an element with the Zones tab (reference manual pp. 436-437, 443): a row per channel of the project
		// with a dot on each side, checked while the channel is locked to that side of the fader section, where it
		// stays out of the scrolling. It shows nothing more once the element goes.
		void showZones(Rml::Element& element);
		// Fills an element with the History tab (reference manual pp. 443-444, 450): the undo steps that changed
		// mixer parameters, with the line between the done and the undone ones, which a click on a row or a drag of
		// the line moves, undoing or redoing up to there. It shows nothing more once the element goes.
		void showHistory(Rml::Element& element);

		// The ids of the channels the strips show, in order.
		std::vector<uint64_t> shown() const { return m_shown; }
		// The selected channels and busses.
		const std::set<uint64_t>& selection() const { return m_selected; }

		// Selects the channels of the tracks, as the project window's track selection asks (Sync Selection in Project
		// Window and Mixer, reference manual p. 1600), without reporting it to MixerActions::selected. Tracks whose
		// channels the mixer doesn't show are skipped; when it shows none of them, its selection stays.
		void selectTracks(const std::vector<uint64_t>& tracks);

		// The channel settings window's: shows the track's channel, or nothing for a track without one.
		void showTrack(uint64_t track);
		uint64_t track() const { return m_track; }
		// Shows the control panel of an insert slot, e.g. for Open Destination of a modulation connection.
		void openInsertPanel(uint64_t slot);
		// Whether it follows the Edit Channel Settings buttons and the track selection (on by default).
		bool follows() const { return m_follows; }
		// Recall Snapshot x (reference manual p. 452) as the mixer's toolbar recalls it, with its selected channels.
		void recallSnapshot(int number);
		// Drives the toolbar's transport buttons (reference manual p. 417) from the transport, the project's tempo and
		// signature and the time formats as the project window's transport bar does (TransportControls).
		void setTransport(std::unique_ptr<TransportControls> transport);

	private:
		void ProcessEvent(Rml::Event& event) override;
		// The strips go with the document of a closed window, before its mixer does.
		void OnDetach(Rml::Element* element) override;
		void requestProject();
		// For the steps of a gesture of what on a channel: once the last one is answered, the strip shows the engine's
		// value, which the step's channel.changed brought; a refused one reads the project, so the control shows the
		// engine's value again.
		std::function<void(const engine::Result&)> whenAnswered(std::string what, uint64_t channel);
		void requestView();
		// The view from mixer.get or mixer.changed: what it hides, its zoom and its Zones tab's locks.
		void showView(const engine::Json& view);
		// The Zones tab (reference manual pp. 436-437, 443): showZones fills its element, showZonesList the rows,
		// and setLocked sends a dot's mixer.set.
		void showZonesList();
		void setLocked(uint64_t id, const std::string& side, bool locked);
		// The History tab (reference manual pp. 443-444, 450): requestHistory reads history.get, showHistoryList the
		// mixer parameter changes, historyJump undoes or redoes up to a position, historyDrag moves the line while
		// it is dragged, and showHistoryButtons enables the toolbar's Undo and Redo.
		void requestHistory();
		void showHistoryList(const engine::Json& history);
		void historyJump(int position);
		void placeHistory(int to); // while the line is dragged: the rows move across it, the line stays
		void historyDrag(const Rml::Event& event);
		void showHistoryButtons(bool undo, bool redo);
		// The zoom palette (reference manual p. 448): width+, width-, height+ or height- a step, with mixer.set;
		// showZoom gives the fader section the steps (channel-width, section-height), which the style sheets size, and
		// disables the palette's buttons and the Functions menu's Zoom items at the ends.
		void zoom(const std::string& step);
		void showZoom();
		// Set Number of Channels (p. 448): with a number set, the scrolled strips share the fader section's width
		// (geometry from data, which code sets); the field shows the number, or else how many strips fit.
		void fitStrips();
		Rml::Element* menu(const std::string& id) const; // one of m_menus
		// The Global Meter Settings items matching the selector, in a meter's context menu and the Functions menu.
		Rml::ElementList meterItems(const std::string& selector) const;
		// A send slot's menu (reference manual pp. 554, 556), pinned to its row and named pre/post position.
		// Removing or rebuilding the row, or resetting the project, cancels the remembered action.
		void showSendMenu(Rml::Element& row);
		void sendMenuClick(bool addEffect);
		void showDirectRoutingMenu(Rml::Element& section);
		void showPannerMenu(Rml::Element& control);
		// Assign to Modulator (reference manual p. 1072) in the context menu that a press on a control opens.
		void showModulatorMenu(Rml::Element& pressed);
		// The channels Copy and Paste of the Functions menu work on, in the mixer's order: the selected ones, or the
		// channel settings window's, with settings to copy (not MIDI or VCA channels or busses). showFunctions
		// disables those and the menu's Save and Load Selected Channels while there are none.
		std::vector<uint64_t> settingsChannels() const;
		void showFunctions();
		void show();
		// Fills the Functions menu's Control Room Cue Channels submenu (reference manual p. 462), once per change of
		// the project's cue mixes or the control room.
		void showCueChannels();
		// The value dialog of the Control Room Cue Channels submenu (p. 462): the cue-value.rml dialog document,
		// shown while a cue channel's Level or Click Pan is asked for.
		void openCueValue(int slot, const std::string& field);
		// One channel's JSON changed in m_project: its strip and what else shows it, not every strip (#1881).
		void showChannel(uint64_t id);
		// Drops pending clicks that the mixer's project has caught up with.
		void settleClicks();
		struct PendingClick;
		// Shows a Mute or Solo click on its button, keeps it there while its channel.set is out, and returns the
		// command's done: a refused command shows the engine's state again.
		std::function<void(const engine::Result&)> showClick(
			Rml::Element& button, uint64_t channel, const std::string& control, bool checked, bool defeated = false);
		// The click a Mute or Solo button shows instead of the mixer's project, or null once it has caught up with it.
		const PendingClick* pendingClick(uint64_t channel, const std::string& control) const;
		void showStates();
		void buildStrips(const std::vector<const MixerChannel*>& strips);
		// The strip's processing and send sections, empty, with their controls' markup by section in contents. A
		// section gets them in fillSections once it is shown: RmlUi updates, styles and lays out hidden elements too,
		// so controls nobody sees would cost every frame time (#3177). sectionsWait tells whether a shown one waits.
		std::string stripSections(const MixerChannel& channel, std::map<std::string, std::string>& contents) const;
		bool sectionsWait() const;
		void fillSections(Rml::Element& strip, const MixerChannel& channel);
		// The context menu with Assign to Modulator for the controls that modulators move, of a strip or a section just
		// filled, where they have no menu of their own.
		static void addModulatorMenus(Rml::Element& within, const MixerChannel& channel);
		void updateStrip(Rml::Element& strip, const MixerChannel& channel);
		// A strip's fader and one of its toggles, as the automation plays them if it does.
		void showFader(Rml::Element& strip, const MixerChannel& channel);
		void showButton(Rml::Element& strip, uint64_t channel, const engine::Json& json, const std::string& control);
		// A strip's equalizer curve display, as the automation plays the equalizer and the cuts if it does.
		void showEqualizer(Rml::Element& strip, const MixerChannel& channel);
		// What the mouse changed in a curve display.
		void changeEqualizer(Rml::Element& display, const Rml::Event& event);
		// A strip's panner miniature (the room from the top, reference manual pp. 815-820), where the strip's channel
		// has the surround panner.
		void showPanner(
			Rml::Element& strip, const MixerChannel& channel, const engine::Json& json, engine::Panner panner);
		// The miniatures of the sends and cue sends whose destination gives them the surround panner, made and removed
		// with it (docs/features/surround.md).
		void showSendPanners(Rml::Element& strip, const MixerChannel& channel, const engine::Json& json);
		// What a drag in a panner miniature changed: pan and the rear-front or bottom-top position.
		void changePanner(Rml::Element& view, const Rml::Event& event);
		// The controls that the last automation.values moved.
		void showPlaying();
		void requestHardwarePorts();
		void showHardwareRouting(Rml::Element& strip, const engine::Json& bus);
		void changeHardwareRoute(Rml::Element& control, const Rml::Event& event);
		// The strip's Read, Write and Trim Automation buttons (reference manual pp. 870-871, 888): R from its lanes'
		// read flags, W from the track's writeAutomation and whether a pass runs on one of its lanes, only on plugin
		// parameters when all of those are, and T from trimAutomation.
		void showAutomation(Rml::Element& strip, const MixerChannel& channel);
		void showWriting(const engine::Json& writingLanes);
		// The strip's tint: its track's color, the name's attribute color, as background-color at the color strength,
		// or none, the theme's look.
		void tintStrip(Rml::Element& strip) const;
		void showVisibilityList();
		void setHidden(uint64_t id, bool hidden);
		void setTypeHidden(const std::string& type, bool hidden);
		void sendView(engine::Json parameters);
		// The channel selection (reference manual pp. 449, 496): a click selects a channel, Ctrl/Cmd-click toggles
		// it, Shift-click selects the range from the anchor; a right click on one that isn't selected selects it
		// alone, for the context menu. Find Track/Channel selects the channel it finds.
		// A channel of a link group that links the selection takes the group's channels along (p. 460).
		// While the Functions menu's Scroll to Selected Channel is on (p. 461), selecting a channel also scrolls the
		// fader section to show its strip.
		void select(uint64_t id, bool additive, bool range);
		void reportSelection(); // MixerActions::selected
		// The strips' selection and the toolbar's link group options.
		void showSelection();
		// The selected channels, not busses, in the mixer's order; the link group the first of them that has one is in,
		// with controlled the one it controls as a VCA fader before the one it is in (nested VCA faders, p. 518).
		std::vector<uint64_t> selectedChannels() const;
		const engine::Json* selectedGroup(bool controlled) const;
		// The link group options for the selected channels (reference manual pp. 459-460, 517): link (the toolbar's
		// Link: unlinks the group of a selected channel, or opens the Link Group Settings dialog for a new group of
		// them), new (Link Selected Channels: that dialog), settings (Edit Link Group Settings), the modes suspend
		// (Sus), absolute (Abs) and quick (Q-Link), and vca (Add VCA Track to Selected Tracks).
		void linkSelected(const std::string& command);
		// The link modes on channel.set's parameters (pp. 460-461): the channel alone (linked false) while Sus is on or
		// Alt held, absolute while Abs is on, and with quick, the other selected channels as quickLink while Q-Link is
		// on or Shift+Alt held, when the channel is selected.
		void applyLinkModes(engine::Json& parameters, bool quick = true) const;
		// Input or Output Routing, with Shift+Alt for one destination on the selection and Shift for consecutive
		// destinations (p. 471), in one transaction. Each channel must offer its assigned destination in its list.
		// destination: a value of the list, see inputChoices and outputChoices.
		void setRouting(const MixerChannel& source, const std::string& param, const std::string& destination);
		// The selected channels' tracks, in mixer order, without those inside other selected folders.
		std::vector<uint64_t> selectedTracks() const;
		// The visibility agents that work on the selection, the tracks' data or a channel's connections (reference
		// manual p. 456).
		void agent(const std::string& agent);
		// Move Selected Channels (reference manual p. 496): newFolder, previous, next, first or last.
		void moveSelected(const std::string& command);
		// Leaves the notepad or the name being typed in, whose blur sends its text: before its strip or the mixer goes,
		// and on project.reset, which drops it.
		void leaveNotes();
		// Dragging channels (reference manual pp. 496-497): the dragged channels take the place of the one dropped
		// on, after it when they came from the left, before it otherwise; busses keep their places.
		bool dropAfter(uint64_t onto) const;
		// Moves the selected tracks into onto's folder at that side of it, in one undo step.
		void dropTracks(uint64_t onto, bool after);
		void showDropLine(uint64_t onto, bool after);
		void hideDropLine();
		void showAgentsMenu();
		void showSettingsToolbar();
		void goTo(uint64_t track);
		const MixerChannel* channelOf(Rml::Element* element) const;
		const MixerChannel* channelOfTrack(uint64_t track) const;
		// The Quick Controls section (reference manual p. 495): the shown tracks' slots and the parameters a slot can
		// be assigned, from quickControl.list and parameter.list, while the section is shown. requestQuickControls asks
		// for all shown tracks, requestQuickControl for one, showQuickControls fills the strips, and changeQuickControl
		// sends quickControl.assign or a quickControlStep for a slot's list or value.
		void requestQuickControls(bool parameters = true);
		void requestQuickControl(uint64_t track, bool parameters = false);
		void showQuickControls(uint64_t track);
		void showQuickControls();
		void changeQuickControl(Rml::Element& control, Rml::Event& event);
		bool quickControlShows(uint64_t track, uint64_t channel) const;
		// The Quick Controls section header's Show Quick Controls as menu (reference manual pp. 495-496): whether the
		// slots show destination and value separately or combined, and updating the strips and menu to it.
		enum class QuickControlsView : uint8_t
		{
			Separate,
			Combined,
		};
		void showQuickControlsView();
		// Show Automated QC Assignments (reference manual pp. 1012-1013), from the section header's menu: shows the
		// automation tracks of the track's assigned parameters that have points, and of volume whether or not it has
		// a lane.
		void showAutomatedQuickControls(uint64_t track);
		// The meters' values, per channel in m_metered: each audio channel's peak and its peak mark, held as the
		// Global Meter Settings say (empty without Hold Peaks), then the peak level.
		std::vector<std::vector<std::string>> readMeters();
		// A user setting the mixer shows: audio.defaultSendLevel, or a Global Meter Setting.
		void setting(const std::string& key, const engine::Json& value);
		void showMeters(const std::vector<std::vector<std::string>>& shown);
		// The Channel Overview and the Meter Bridge (reference manual p. 439), in the mixer windows: showOverview
		// fills the overview's boxes from the shown channels and showOverviewSelection marks the selected ones;
		// showBridge fills the bridge's cells from the metered channels in the meter type mixer.meterBridgeType
		// picks, and showBridgeMeters gives them the frame's levels; showPanels refreshes both when shown or hidden.
		// As Wave, collectBridgeWavePeaks takes every frame's highest levels, showBridgeWave pushes them on the 50 ms
		// clock into each side's history over the last few seconds and draws them as one <curve> per side.
		void showOverview();
		void showOverviewSelection();
		void showBridge();
		void showBridgeMeters(const std::vector<std::vector<std::string>>& shown);
		void collectBridgeWavePeaks();
		void showBridgeWave(int64_t tick);
		void showPanels();
		// The display line's pop-up menu (reference manual p. 459), or with vca the VCA fader's (p. 516), filled for
		// the channel as it opens; link does what its item says.
		void showLinkMenu(uint64_t channel, bool vca = false);
		// Find Track/Channel (reference manual pp. 449-450): fills its selector with a search field and the channels
		// that the type filter doesn't hide; find narrows it to the names with the text, reveal shows the channel
		// picked, again if it was hidden, selects it and scrolls its strip into view once it is there.
		void showFindMenu();
		void find(const std::string& text);
		void reveal(uint64_t channel);
		void scrollToRevealed();
		// Link Mixer Windows (reference manual p. 462, MixerLink): the linked windows continue one another, so that
		// each starts where the previous one's visible channels end. The chain counts positions in the list of all
		// channels the mixer shows, the same for every linked window, so a channel a window locks to a side of its
		// fader section, out of its scrolling, still counts where it belongs.
		int mixerNumber() const;
		int scrolledChannels() const;
		// The positions in the shown list of the channels in the scrolled part, in order.
		std::vector<int> scrolledIndices() const;
		// The shown list index of the chain's first channel, whose lock, if it has one, shows first.
		int firstVisibleChannel() const;
		// The shown list positions the window covers, from its first channel to the end of the scrolled strips that
		// fit.
		int visibleChannels() const;
		void scrollToChannel(int index);
		// Where the chain starts after the user's scroll: the first channel in the scrolled part at the left edge.
		void syncChainStart();
		// The strip width of a scrolled channel, or 0 before layout.
		float stripWidth() const;
		void link(const std::string& item);
		// The Link Group Settings dialog (link-group-settings.rml, reference manual pp. 457-459) for the link group id,
		// filled from it, or with id 0 for a new group of the channels; OK sends what it shows with linkGroup.set, or
		// linkGroup.add for a new group. showLinkSettings enables its fields for Use VCA
		// Fader, which turns the volume off and, when vcaChanged, on again without it (p. 517).
		void openLinkSettings(uint64_t id, const std::vector<uint64_t>& channels = {});
		void showLinkSettings(bool vcaChanged);
		void linkSettingsEvent(Rml::Event& event);
		// Sends a link group change that takes channels from the VCA fader that controls them once the user answered
		// whether they keep the combined automation (link-group-automation.rml, reference manual pp. 461, 516, 518):
		// with keepAutomation, or without it to revert to their own; Cancel sends nothing. Without such channels
		// (asks false) it sends the change at once.
		void sendLeavingVca(const std::string& command, engine::Json parameters, bool asks);
		void keepAutomationEvent(Rml::Event& event);
		// The Channel Latency section and overview (#119, reference manual pp. 498-499): requestLatencies reads
		// channel.latency for the shown channels into m_latency, showLatencies writes each strip's readout from it,
		// and openLatencyOverview opens the overview dialog (channel-latency.rml) for one channel, which
		// fillLatencyOverview fills.
		void requestLatencies();
		void showLatencies();
		void openLatencyOverview(uint64_t channel);
		void fillLatencyOverview(const engine::Json& latency);

		EngineBinding& m_binding;
		const StringTable& m_strings;
		const std::string m_stepOwner; // begins the whats of its steps (EngineBinding::stepOwner)
		Docking& m_docking;
		Rml::ObserverPtr<Rml::Element> m_root;
		Rml::ObserverPtr<Rml::Element> m_strips;             // the fader section's scrolled part
		Rml::ObserverPtr<Rml::Element> m_faderSection;       // the fader section with its locked zones
		Rml::ObserverPtr<Rml::Element> m_zoneLeft;           // the strips locked to its left (the Zones tab)
		Rml::ObserverPtr<Rml::Element> m_zoneRight;          // and to its right
		Rml::ObserverPtr<Rml::Element> m_filter;             // the channel type filter's button
		Rml::ObserverPtr<Rml::Element> m_visibility;         // the Visibility tab's element
		Rml::ObserverPtr<Rml::Element> m_zones;              // the Zones tab's element
		Rml::ObserverPtr<Rml::Element> m_history;            // the History tab's element
		Rml::ObserverPtr<Rml::Element> m_window;             // its context's root, which every mouseup reaches
		std::vector<Rml::ObserverPtr<Rml::Element>> m_menus; // in the document's body
		Rml::ObserverPtr<Rml::Element> m_sendSource;         // the send row whose menu opened, while it still exists
		Rml::ObserverPtr<Rml::Element> m_directSource;       // the Direct Routing section whose menu opened
		Rml::ObserverPtr<Rml::Element> m_quickSource;        // the Quick Controls header whose menu opened
		Rml::ObserverPtr<Rml::Element> m_pannerSource;       // the pan control whose menu opened
		int m_sendNumber = 0;
		bool m_sendPre = false; // the position named when the menu opened, even if another client changes the send
		std::string m_view;
		MixerKind m_kind = MixerKind::LowerZone;
		MixerActions m_actions;
		uint64_t m_track = 0;  // the channel settings window's
		bool m_follows = true; // the channel settings window's Follow
		bool m_syncs = false;  // its channel visibility follows the track visibility (#166)

		engine::Json m_project = engine::Json::object();
		engine::Json m_hardwarePorts = engine::Json::object();
		// The control room as controlRoom.get gave it, for the Functions menu's Control Room Cue Channels (p. 462).
		engine::Json m_room = engine::Json::object();
		std::string m_cueMenuRml;    // the cue channels submenu's markup as it stands
		ChannelSteps m_channelSteps; // channel.changed until their step's history.changed (#1881)
		uint64_t m_projectRead = 0;  // EngineBinding::handed when m_project last took a read or a channel's change
		// What the Mute and Solo buttons show while their channel.set is out (#1880), by channel and control: a project
		// read or channel change from before a command doesn't take its click back. A click stays until the project has
		// caught up with the last command's answer, which shows what the engine made of it.
		struct PendingClick
		{
			int out = 0;           // its commands not answered yet
			uint64_t answered = 0; // when the last one's answer was handed on (EngineBinding::handed)
			bool checked = false;
			bool defeated = false; // solo defeat
		};
		std::map<std::pair<uint64_t, std::string>, PendingClick> m_pendingClicks;
		std::vector<MixerChannel> m_channels;
		std::set<uint64_t> m_writing; // the automation lanes write passes run on (automation.writing)
		std::set<uint64_t> m_hidden;
		std::set<std::string> m_hiddenTypes;
		int m_channelWidth = engine::g_mixerZoomDefault; // the zoom palette's steps
		int m_sectionHeight = engine::g_mixerZoomDefault;
		int m_channelCount = 0;          // Set Number of Channels, 0 for none
		std::set<uint64_t> m_lockedLeft; // the Zones tab's locks (reference manual pp. 436-437, 443)
		std::set<uint64_t> m_lockedRight;
		std::vector<uint64_t> m_shown;
		std::vector<int>
			m_shownSides; // each shown channel's place: 0 in the scrolled part, 1 or 2 locked left or right
		// The History tab (reference manual pp. 443-444, 450): the undo steps, their position, and while its line is
		// dragged where it is, the mouse's last y and the rows' middles in the list's content.
		engine::Json m_historySteps = engine::Json::array();
		int m_historyPosition = 0;
		std::vector<int> m_historyMixer; // each mixer parameter change's index in m_historySteps
		bool m_historyDragging = false;
		int m_historyDragTo = 0;
		float m_historyMouse = 0.0F;
		std::vector<float> m_historyMiddles;
		std::map<uint64_t, Rml::Element*> m_stripOf;          // by channel id, while m_strips lives
		std::map<uint64_t, std::set<std::string>> m_unfilled; // the sections still without controls, by channel id
		MeterReader& m_meterReader;
		std::shared_ptr<std::vector<uint64_t>> m_metered; // the channels whose strips have meters
		bool m_loading = false;
		bool m_stale = false;
		uint64_t m_dragged = 0;         // the channel whose name a mouse button went down on
		uint64_t m_pressed = 0;         // the channel a left button went down on, until it goes up
		bool m_pressedPlain = false;    // that press had no modifier key
		bool m_pressedSelected = false; // the pressed channel was selected already
		bool m_dragMoved = false;       // the drag showed its drop line, so the press was a drag, not a click
		uint64_t m_dropTarget = 0;      // the channel the drag would drop on, until the mouse leaves the fader section
		bool m_dropAfter = false;       // the side of m_dropTarget the drop line shows
		Rml::ObserverPtr<Rml::Element> m_dropLine; // the green line at the drop position (reference manual p. 496)
		std::set<uint64_t> m_selected;             // the selected channels
		std::vector<uint64_t> m_awaited;           // selectTracks' tracks, while the project read lacks one of them
		uint64_t m_anchor = 0;                     // the last channel a click selected, for Shift ranges
		bool m_scrollToSelected = false;           // the Functions menu's Scroll to Selected Channel (p. 461)
		bool m_linked = false;                     // Link Mixer Windows (p. 462)
		int m_chainStart = 0;                      // its first channel in the shown list, for MixerLink
		int m_viewSends = 0;                       // its mixer.set commands not answered yet
		uint64_t m_linkChannel = 0;                // the channel whose display line's or VCA fader's menu opened last
		bool m_linkVca = false;                    // the VCA fader's menu, for the group the channel controls
		uint64_t m_revealing = 0;                  // the channel Find Track/Channel picked, until its strip is in view
		Rml::ObserverPtr<Rml::Element> m_linkDialog;        // link-group-settings.rml while open
		uint64_t m_linkDialogGroup = 0;                     // the group it is for, 0 for a new one
		std::vector<uint64_t> m_linkDialogChannels;         // the new group's channels
		Rml::ObserverPtr<Rml::Element> m_keepDialog;        // link-group-automation.rml while open
		std::pair<std::string, engine::Json> m_keepCommand; // the change it asks about
		bool m_suspended = false;                           // Sus on the toolbar
		bool m_absolute = false;                            // Abs on the toolbar
		bool m_quickLink = false;                           // Q-Link on the toolbar
		// The Channel Latency section's values (#119), by channel: each channel's channel.latency entry.
		std::map<uint64_t, engine::Json> m_latency;
		Rml::ObserverPtr<Rml::Element> m_latencyDialog;  // channel-latency.rml while open
		Rml::ObserverPtr<Rml::Element> m_cueValueDialog; // cue-value.rml while open
		uint64_t m_latencyDialogChannel = 0;             // the channel it shows
		bool m_updating = false;                         // while the strips show the project's values
		bool m_dropping = false;                         // while another project drops the notes being typed
		// The Quick Controls section (reference manual p. 495): each shown track's slots as quickControl.list has them,
		// with the parameters its channel offers (parameter.list), by track; and whether the section shows.
		std::map<uint64_t, engine::Json> m_quickControls;
		std::map<uint64_t, engine::Json> m_quickParameters;
		bool m_quickControlsVisible = false;
		QuickControlsView m_quickControlsView = QuickControlsView::Separate;
		SoloHold m_soloHold;
		double m_defaultSendLevel = 0.0;   // the user setting audio.defaultSendLevel
		bool m_selectOnSolo = false;       // ui.selectOnSolo: a click on Solo selects the channel
		bool m_showTrimAutomation = false; // mixer.showTrimAutomation: show the strips' Trim Automation button
		// Colorize Mixer Channels (reference manual pp. 1621-1622): ui.colorizeMixerChannels, ui.colorStrength,
		// ui.showSelectedChannelColor and ui.selectionBrightness, which tintStrip applies.
		bool m_colorize = false;
		int64_t m_colorStrength = 50;
		bool m_showSelectedColor = false;
		int64_t m_selectionBrightness = 50;
		// The Global Meter Settings (reference manual p. 467): meter.holdPeaks, meter.holdForever, meter.peakHoldTime;
		// and meter.fallback (p. 1614).
		bool m_holdPeaks = true;
		bool m_holdForever = false;
		std::chrono::milliseconds m_peakHoldTime{2000};
		double m_fallback = 20.0; // dB per second
		// The +3 dB digital scale's color handles (meter.colorHandles, pp. 467-468), which the channel meters draw.
		std::string m_handles;
		struct HeldPeak
		{
			float level = 0.0f;
			std::chrono::steady_clock::time_point at;
			float bar = 0.0f; // the level the bar shows, which falls back from the peaks
		};
		std::map<uint64_t, std::vector<HeldPeak>> m_held; // each metered channel's peak marks and bars, per side
		// The dB that each metered channel's gain reduction bars show, which fall back as the meters' do.
		std::map<uint64_t, std::array<float, engine::StripModuleCount>> m_reductions;
		std::chrono::steady_clock::time_point m_metersRead; // when readMeters read them last
		Rml::ObserverPtr<Rml::Element> m_meterMenu;
		// The mixer window's Channel Overview and Meter Bridge (reference manual p. 439), and what fills them.
		Rml::ObserverPtr<Rml::Element> m_overview;
		Rml::ObserverPtr<Rml::Element> m_bridge;
		std::string m_overviewRml;        // the overview boxes' markup as it stands
		std::string m_bridgeKey;          // what the bridge's cells are for: meter type, channels and their names
		std::string m_bridgeType = "ppm"; // mixer.meterBridgeType
		// The Meter Bridge's Wave history: each metered channel's sides, the highest level of every 50 ms over the
		// last few seconds, in fractions of the meter's scale against the clock in seconds.
		struct BridgeSample
		{
			double time = 0.0;
			float value = 0.0F;
		};
		std::map<uint64_t, std::vector<std::deque<BridgeSample>>> m_bridgeHistory;
		// Each side's highest level since the last 50 ms tick.
		std::map<uint64_t, std::vector<float>> m_bridgePeaks;
		// The last tick the history has a sample for, so that ticks a slow frame skipped still get one.
		int64_t m_bridgeWaveTick = 0;

		std::unique_ptr<TransportControls> m_transport;
		std::vector<Subscription> m_subscriptions;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it went
		bool m_routeAll = false;       // Shift+Alt at the input event, before a routing drop-down emits its change
		bool m_routeIncrement = false; // Shift without Alt at that input event
		bool m_altHeld = false;        // Alt without Shift at that input event: Sus while held (p. 460)
		// The toolbar's snapshot buttons and the Snapshots tab (#542), except in the channel settings window.
		std::unique_ptr<MixerSnapshots> m_snapshots;
		std::unique_ptr<InsertRack> m_insertRack;
		std::map<std::string, std::unique_ptr<ModulatorMenu>> m_modulatorMenus; // by the context menu they are in
		DevicePanels m_devicePanels{m_binding, m_strings, [this](const std::string& device, const std::string& panel)
			{
				if (m_actions.openDevicePanel)
					m_actions.openDevicePanel(device, panel);
			}};
	};

	// The linked mixer windows (Link Mixer Windows, reference manual p. 462): they continue one another, so that
	// together they show every channel of the fader section on several monitors. Each linked window starts where the
	// previous one's visible channels end, and scrolling one moves the whole chain by that amount. The mixers
	// register while their windows are open; the app owns the link and gives it to each mixer.
	class MixerLink
	{
	public:
		void add(Mixer& mixer);
		void remove(Mixer& mixer);
		// The windows' widths, their number of channels or the link state changed: the chain is laid out again.
		void update();
		// A linked mixer's fader section scrolled: the chain follows.
		void scrolled(Mixer& from);

	private:
		// Places the windows in window order, window1 first at start, each the previous one's visible channels on.
		void align(int start);
		std::vector<Mixer*> m_mixers; // in window order
		bool m_aligning = false;      // while the chain scrolls its windows, which each would report
	};
}
