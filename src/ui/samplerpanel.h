// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/enginebinding.h"
#include "ui/rmlui.h"
#include "ui/stringtable.h"
#include "ui/timeformat.h"

#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>
#include <RmlUi/Core/Types.h>

#include <array>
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
}

namespace gnubase::ui
{
	// The sampler panel (#1029, reference manual pp. 710-717, 730, docs/features/sampler-track.md), a panel of the
	// lower zone that shows the selected sampler track: its toolbar (Undo and Redo of the panel's own history, which
	// move only steps that changed a sampler's settings, p. 730, Read Automation, the event received indicator,
	// Snap to Zero Crossing, Import Audio File, the sample's file name, Normalize Sample, Trim Sample, Revert to Full
	// Sample, Drag MIDI Phrase to Project, which the event display hears dropped on a track's lane (p. 720), Lock
	// Parameter Settings and MIDI Reset), the waveform display with the markers of the sample's start and
	// end, the loop, the fades and the loop crossfade, the bars between start and end and between the loop's ends and,
	// in Manual slice mode, the slice markers that an Alt-click adds or removes and a drag moves (p. 720), with its
	// ruler and zoom sliders (p. 717), the Playback, Pitch, Filter, Amp and LFO sections with a control per sampler
	// parameter (from processor.list), among them the slicing modes' Slice mode, Slices, Sample tempo and Grid, and the
	// keyboard section with the pitchbend range, the root key and the key range above a keyboard that shows them, with
	// a handle for each (p. 730). The root gets the class empty while the selected track isn't a sampler track.
	//
	// Controls, markers, bars and handles set the sampler's parameters (parameter.set), a drag or a widget's gesture
	// one undo step (EngineBinding::sendStep); a click on a key sets the root key. A file dropped on the panel, or
	// chosen with Import Audio File, loads into the sampler (sampler.load path), keeping the settings with Lock
	// Parameter Settings; Normalize Sample runs sampler.normalize with the toolbar's Normalization Level (p. 735), Trim
	// Sample and Revert to Full Sample sampler.trim (p. 715), Trim Sample to the range a drag selects in the display
	// or else to Start and End, and the display shows the part of the file the sampler plays. Why a load, Normalize
	// Sample, Trim Sample or MIDI Reset failed shows in the toolbar (#1122). A press in the display gives the panel the
	// keyboard focus, its focus zone sampler, whose key commands zoom the display. Lock Parameter Settings, the
	// Normalization Level and Snap to Zero Crossing are the user setting ui.samplerPanel, so they last when the panel
	// is made anew, and so is the ruler's format. Use it on the UI thread; the binding must outlive it.
	class SamplerPanel final : private Rml::EventListener
	{
	public:
		// importSample asks for a file to load into the sampler track, with the settings kept or not.
		SamplerPanel(EngineBinding& binding, const StringTable& strings, Rml::Element& element,
			std::function<void(uint64_t track, bool keepSettings)> importSample = {});
		~SamplerPanel() override;
		SamplerPanel(const SamplerPanel&) = delete;
		SamplerPanel& operator=(const SamplerPanel&) = delete;
		SamplerPanel(SamplerPanel&&) = delete;
		SamplerPanel& operator=(SamplerPanel&&) = delete;

		// Shows a track (0: none) of the project as project.get returned it, the loads-th answer, which the binding
		// handed on as EngineBinding::handed() returned read, as the inspector does (ui/inspector.h).
		void update(uint64_t track, const engine::Json& project, uint64_t loads, uint64_t read);

		// The sampler track it shows, 0 for none.
		uint64_t track() const { return m_track; }

		// Loads the audio file at path into a sampler track, keeping its settings or not, and shows why it failed.
		void load(uint64_t track, const std::string& path, bool keepSettings);

		// An audio event dropped on target, e.g. dragged from the event display (reference manual p. 710): when target
		// lies in the panel and it shows a sampler track, loads the event's section into it as a dropped file loads,
		// and returns true.
		bool dropEvent(uint64_t event, const Rml::Element& target);

		// Tells of Drag MIDI Phrase to Project (reference manual pp. 720, 735-736) dropped outside the panel's window,
		// e.g. on the project window's event display when the panel is in a window of its own: the sampler track and
		// where the mouse is, in the panel window's pixels (AppUi).
		void onPhraseDrop(std::function<void(uint64_t, float, float)> drop) { m_phraseDrop = std::move(drop); }
		// Whether the mouse holds Drag MIDI Phrase to Project.
		bool draggingPhrase() const;

		// The display's zoom by key command (p. 717): in, out, inVertically, outVertically or full. It can while the
		// panel shows a sample.
		void zoomBy(const std::string& action);
		bool canZoom() const { return m_track != 0 && m_length > 0; }

	private:
		struct Parameter
		{
			uint32_t id = 0;
			std::string name;
			double minimum = 0.0;
			double maximum = 1.0;
			double defaultValue = 0.0;
			std::string unit;
			bool stepped = false;
			std::vector<std::string> options;
			// Null for most, such as the envelopes' nodes. Kept, since every project read shows all the parameters,
			// also while no sampler track is selected, and a search of the panel for each took longer than all else.
			Rml::ObserverPtr<Rml::Element> control;
		};

		void ProcessEvent(Rml::Event& event) override;
		void build(const engine::Json& processors);
		void requestHistory();
		void showHistory();
		void show();
		void readTrim();
		void showMarkers();
		double markerShare(const std::string& marker) const;
		double crossfadeLimit() const;
		double ordered(const std::string& marker, double share) const;
		void snapToZero(const std::string& marker, int gesture);
		void snapBarToZero(const std::string& id, int gesture);
		void listen(bool on);
		void readPorts(const engine::Json& ports);
		void received(const engine::Json& activity);
		void ask();
		void showView();
		void zoom(const std::string& slider, double value);
		double minimumWidth() const;
		void sendLoad(const engine::Json& parameters);
		double viewed(double position) const;
		void set(uint32_t id, double value, int gesture);
		double mouseShare(float mouseX) const;
		void drag(const Rml::Event& event);
		void trim(bool full);
		void dragKey(const Rml::Event& event);
		void dragBar(const Rml::Event& event);
		std::vector<double> sliceMarkers() const;
		std::string sliceKey() const;
		void sendSlices(const std::vector<double>& markers, int gesture, const std::string& description);

		// The envelope editors (pp. 722-727, samplerenvelopes.cpp): one envelope's nodes, a time in seconds from the
		// note's start and a level from 0 to 1 each, and the sustain node's index.
		struct EnvelopeNode
		{
			double time = 0.0;
			double level = 0.0;
		};
		struct EnvelopeView
		{
			std::vector<EnvelopeNode> nodes;
			int sustain = 0;
		};
		EnvelopeView envelopeView(int envelope) const;
		double nodeValue(int envelope, int offset, double fallback) const;
		double envelopeSpan(int envelope, const EnvelopeView& view) const;
		std::string envelopeKey(int envelope) const;
		void sendEnvelope(int envelope, const EnvelopeView& view, int gesture, const std::string& description);
		void showEnvelopes();
		void dragNode(const Rml::Event& event);
		bool doubleClickEnvelope(const Rml::Event& event, Rml::Element* target);
		void pickNode(const Rml::Event& event, Rml::Element* target);
		void menuAction(int envelope, const std::string& action);
		bool moveNodes(EnvelopeView& view, int envelope, double time, double level, int from = 0) const;
		enum class Insert : uint8_t
		{
			Plain,   // among the nodes
			Shift,   // the nodes from its start on move later (Fixed Mode off)
			Replace, // the nodes it covers go (Fixed Mode on)
		};
		static std::vector<int> insertNodes(
			EnvelopeView& view, int envelope, std::vector<EnvelopeNode> added, Insert how);
		void pressNode(const Rml::Event& event, Rml::Element* target, bool click);
		void selectNodes(int envelope, std::set<int> nodes, int focus);
		void beginRectangle(Rml::Element& plot);
		void dragRectangle(const Rml::Event& event);
		bool envelopeKeyDown(const Rml::Event& event, Rml::Element* target);
		void changeNodeField(int envelope, bool time, double value, int gesture);
		void dragSlice(const Rml::Event& event);
		void addOrRemoveSlice(float mouseX);
		void setBar(const std::string& id, double first, double second, int gesture);
		void showMessage(const std::string& text);
		void showError(const char* id, const std::string& error);
		void applySettings(const engine::Json& settings);
		void saveSettings();
		double value(const std::string& name) const;
		const Parameter* parameter(const std::string& name) const;
		std::string stepKey(uint32_t id) const;
		std::string barKey(const std::string& bar) const;
		Rml::Element* find(const std::string& id) const;

		EngineBinding& m_binding;
		const StringTable& m_strings;
		std::function<void(uint64_t track, bool keepSettings)> m_importSample;
		std::function<void(uint64_t track, float x, float y)> m_phraseDrop;
		const std::string m_stepOwner;
		Rml::ObserverPtr<Rml::Element> m_root;
		std::vector<Parameter> m_parameters; // the sampler's, from processor.list
		// Reads m_values from m_channel, with what the automation plays now (automation.values).
		void readValues();
		std::map<uint32_t, double> m_values; // the channel's, the defaults filled in
		uint64_t m_track = 0;
		uint64_t m_selected = 0; // the track update showed last, a sampler track or not
		uint64_t m_loads = 0;
		uint64_t m_read = 0;
		engine::Json m_channel;        // the sampler track's, null without one
		std::vector<uint64_t> m_lanes; // its automation lanes
		bool m_reading = false;        // all of them read: Read Automation is on (p. 712)
		uint64_t m_media = 0;          // the media file its sample plays
		int64_t m_fileLength = 0;      // in its frames
		int64_t m_trimFrom = 0;        // the file's frame where the sample starts, which Trim Sample moves (p. 715)
		int64_t m_length = 0;          // the sample's, in the file's frames
		int m_mediaChannels = 1;
		bool m_asking = false;     // media.peaks is in flight
		bool m_again = false;      // and asks again when it answers
		float m_askedWidth = 0.0F; // the display's width in pixels that it showed the part for
		std::string m_dragged;     // the marker a drag moves: the parameter's name
		std::string m_handle;      // the keyboard's handle a drag moves: root, low or high
		std::string m_bar;         // the bar a drag moves: range (Start and End) or loop
		int m_slice = -1;          // the manual slice marker a drag moves (p. 720)
		int m_node = -1;           // the envelope node a drag moves, of the envelope m_envelope (pp. 722-727)
		int m_envelope = -1;
		double m_nodeSpan = 1.0; // the seconds that the envelope editor showed when that drag began
		int m_menuEnvelope = -1; // the envelope and node that the last right click in a graph was at (Set Sustain Node)
		int m_menuNode = -1;
		double m_menuTime = 0.0; // and the time in its graph (Paste)
		// The nodes selected in each envelope and the focused one (p. 726), Fixed Mode (p. 724), the nodes that Copy
		// took (times from the first) and the rectangle that a drag in a graph draws, with the nodes selected before.
		std::array<std::set<int>, 3> m_nodeSelection;
		std::array<int, 3> m_nodeFocus{-1, -1, -1};
		std::array<bool, 3> m_fixed{};
		std::vector<EnvelopeNode> m_clipboard;
		bool m_rectangle = false;
		std::pair<double, double> m_rectangleFrom; // the time and level where it began and where it is now
		std::pair<double, double> m_rectangleTo;
		std::set<int> m_rectangleBase;
		float m_pressY = 0.0F;
		Rml::ObserverPtr<Rml::Element> m_envelopeMenu;       // the graphs' context menu, a child of the document
		engine::Json m_historySteps = engine::Json::array(); // history.get's steps and position, for Undo and Redo
		size_t m_historyPosition = 0;
		std::array<uint32_t, 3> m_envelopeBase{}; // the ids of the envelopes' node counts: pitch, filter and amp
		float m_barMouse = 0.0F;                  // where its drag began
		double m_barFrom = 0.0;                   // and its markers' values then
		double m_barTo = 0.0;
		// The range selected in the display for Trim Sample (p. 715), shares of the sample from its start whether
		// Reverse is on or not, none while they are equal; where the drag that selects it began, while it does, and
		// whether the mouse moved far enough from the press to select (else the press is a click); and where the last
		// press in the panel was, in the window.
		double m_selectedFrom = 0.0;
		double m_selectedTo = 0.0;
		std::optional<double> m_selecting;
		bool m_selectMoved = false;
		float m_pressX = 0.0F;

		// The part of the sample that the display shows (p. 717), shares of it from its start, and the waveform's gain.
		double m_viewStart = 0.0;
		double m_viewWidth = 1.0;
		double m_gain = 1.0;
		float m_rulerWidth = 0.0F;             // the ruler's width in pixels that it showed the part for
		std::array<int64_t, 4> m_asked{};      // media, first and end frame, and pixels of media.peaks' last question
		double m_sampleRate = 48000.0;         // the sample's, which the ruler counts in
		TimeContext m_time;                    // the project's tempo and signatures, for bars and beats
		std::string m_rulerFormat = "seconds"; // barsBeats, seconds or samples, the user setting ui.samplerPanel's

		int m_gesture = 0;      // counts drags down, each one undo step: value fields number theirs up from 1
		bool m_showing = false; // while show sets the controls, whose changes aren't the user's
		engine::Json m_settings = engine::Json::object(); // ui.samplerPanel, with what later versions add to it
		bool m_lock = false;                              // Lock Parameter Settings, the user setting ui.samplerPanel's
		bool m_snapToZero = false;                        // Snap to Zero Crossing, likewise
		double m_level = 0.0;                             // the Normalization Level, dBFS, likewise
		bool m_settingsKnown = false;                     // a change came before settings.get answered: it is newer
		bool m_listening = false; // midi.activityListen is on for the indicator, while it shows a sampler track
		std::set<std::string> m_notInAllInputs; // "backend id" of the MIDI inputs that aren't among all MIDI inputs
		bool m_received = false;                // the event received indicator is lit
		double m_receivedAt = 0.0;              // when it lit up last, by RmlUi's clock
		int m_savesSent = 0; // settings.set sent and not answered: what settings.changed brings meanwhile is older
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
		std::vector<Subscription> m_subscriptions;
		// The file drop event's name, made once, so that removing its listener in the destructor allocates nothing.
		const Rml::String m_dropEvent{g_fileDropEvent};
	};
}
