// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/channelformat.h"
#include "engine/document/surroundpan.h"
#include "engine/engine.h"
#include "ui/enginebinding.h"
#include "ui/stringtable.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

// The panner's views (#188, docs/features/surround.md, reference manual pp. 815-829): the room from the top and from
// the rear, with the speaker buttons around it and the source's handles to drag.
namespace gnubase::ui
{
	class MeterReader;
	class RmlUi;
	class StringTable;

	// What a <panner> shows: the destination's format and the channel's state in the panner.
	struct PannerState
	{
		engine::ChannelFormat destination = engine::ChannelFormat::Stereo;
		bool stereo = false;     // a stereo channel has two handles, its sides, around its position
		bool objectMode = false; // the channel is an ADM object's source track (p. 853)
		double pan = 0.0;        // -1 left to 1 right
		engine::SurroundPan settings;
		engine::SpeakerStates speakers;
		bool linked = false; // a send's that follows its channel's: it shows where that is and can't be changed
	};

	// Whose panner it is: the channel's own, or its send's (1 to 16) or its cue send's (the cue mix's slot, from 1).
	struct PannerSource
	{
		uint64_t channel = 0;
		int send = 0;
		int cue = 0;

		bool own() const { return send == 0 && cue == 0; }
	};

	// A send or cue send of a channel as project.get shows it, or null without one.
	const engine::Json* sendOf(const engine::Json& channel, const PannerSource& source);

	// The format that a send or cue send plays into, or none.
	std::optional<engine::ChannelFormat> sendFormatOf(
		const engine::Json& project, const engine::Json& channel, const PannerSource& source);

	// What a send's or cue send's surround panner shows: its own position and settings, or while it is linked its
	// channel's, as they play. A channel without the surround panner (channelSurround) gives a linked send only its
	// pan.
	PannerState sendPannerState(const EngineBinding& binding, const engine::Json& channel, const PannerSource& source,
		engine::ChannelFormat destination, bool channelSurround);

	// The channel.set parameters that give the panner values: pan and surround, on the channel or in its send.
	engine::Json pannerParameters(const PannerSource& source, engine::Json values);

	// Whether a channel's track is the source track of an ADM object (p. 853).
	bool objectSourceChannel(const engine::Json& project, uint64_t channel);

	// The channel's speaker states (p. 829) as project.get shows them, all enabled where it says none.
	engine::SpeakerStates speakerStatesOf(const engine::Json& channel);

	// The channel.set parameters for a Change event of a panner view: the pan and the surround axes that it changed.
	engine::Json pannerChangeParameters(const PannerSource& source, const Rml::Event& event);

	// A click on a speaker button (p. 829) as channel.set's speakerStates: only the flags the click changes. Ctrl/Cmd
	// solos this speaker alone, sending the others' solo off; mute and disabled stay as the read had them.
	engine::Json speakerClickStates(const engine::Json& channel, const std::string& speaker,
		const std::optional<engine::ChannelFormat>& destination, bool ctrl, bool shift, bool alt);

	// <panner>: the room from the top (view="top", the default) or from the rear (view="rear"), the destination's
	// speaker buttons around it (none in Ambisonics or the mixers' miniatures) and the source's handle(s): the position
	// handle always, and a stereo source's two sides around it. On a speaker destination heights below 0 show the
	// floor. Clicking in the room places the source in a full view; in the miniature views in a mixer, the channel
	// settings or the inspector it starts moving with the first drag, so that a double click that opens the panner's
	// window leaves the source where it is. Dragging dispatches a Change event with pan and front (top view) or pan and
	// height (rear view), or height (top view) and front (rear view) for a middle-button drag, and rotation for a
	// stereo source that Orbit Center turns, plus a gesture id, which the owner sends as channel.set's pan and surround
	// in one undo step. The movement restriction modifiers (p. 823) work while dragging: Shift scales the movement
	// down, Ctrl/Cmd horizontal only, Ctrl/Cmd+Shift vertical only, Alt/Opt the diagonal from bottom left to top right,
	// Alt/Opt+Shift the other one; the restriction attribute sets one without a key. Position Left/Right Channels
	// Independently (p. 823) is such a restriction, "independent": while it is on, a press in the top view of a full
	// view moves the nearer of a stereo source's sides alone, wherever it is, and the other side stays. Every other
	// mode, and the miniatures, move the whole source. Ctrl/Cmd+Alt/Opt+Shift jumps to the positioning handle and drags
	// the source from where it is. In overview mode the handles are shown where they are even outside the room, zoomed
	// out, with a line to where they play and a mark for each side. A double click bubbles up, for the owner to open
	// the panner's window. A linked send's view doesn't drag.
	class PannerView : public Rml::Element
	{
	public:
		explicit PannerView(const Rml::String& tag);
		~PannerView() override;

		// What to show. While a drag's gesture is out, the position it dragged to stays ahead of the engine.
		void show(const PannerState& state);

		// Orbit Center (p. 826): puts the source at the angle degrees from the front, at the distance it is from
		// the center now, and dispatches Change with the new pan, front and, for a stereo source, rotation. Counter
		// Shot is 180 degrees.
		void orbit(double degrees, int gesture = 0);
		void counterShot();
		// The source's angle from the front in degrees, 0 at the front, positive to the right.
		double angle() const;
		// Radius (p. 826): sets the distance of the source from the center to share, 0 to 1, and dispatches
		// Change with the new pan and front.
		void radius(double share, int gesture = 0);

	protected:
		void OnResize() override;

	private:
		void listen(Rml::Event& event);
		void listenDocument(bool listening);       // the middle button's drag follows the mouse in the whole document
		void rebuild();                            // the speaker buttons, for the destination's layout
		void layout();                             // the room's area, the buttons around it, and the handles
		Rml::Vector2<double> viewPosition() const; // the source's displayed coordinates
		double overviewScale() const;              // the room's zoom in overview mode
		Rml::Vector2<double> roomAt(const Rml::Event& event);    // the mouse in the room's coordinates
		Rml::Vector2<double> screenOf(double x, double y) const; // room coordinates to 0 to 1 across and down
		void restrict(double& x, double& y, const Rml::Event& event, bool jump) const;
		void place(double x, double y);
		void press(Rml::Event& event);
		void drag(const Rml::Event& event);
		void letGo();
		// held: the change belongs to a drag, whose gesture the view owns when gesture is 0; else it is a single
		// action or a control's gesture, which the control owns.
		void moveTo(double pan, double front, double height, double rotation, double width, int gesture, bool held);
		void moveSide(double x, double y);
		void dispatch(int gesture);

		PannerState m_state;
		bool m_built = false; // rebuild() has made the destination's speaker buttons
		bool m_dragging = false;
		int m_button = 0;        // 0 left, 2 middle: which button drags
		bool m_relative = false; // move by the mouse's delta from the press, as Jump to Positioning Handle does
		bool m_jump = false;     // Ctrl/Cmd+Alt/Opt+Shift: the modifiers don't restrict the drag
		bool m_documentListening = false;
		Rml::ObserverPtr<Rml::Element> m_document; // where the middle-button drag listens, while it is out
		Rml::Vector2<double> m_at;                 // what the drag's restrictions and its delta start from
		Rml::Vector2<double> m_startMouse;         // the mouse's room coordinates when the drag started
		int m_side = -1;                           // the side handle a drag moves alone: 0 left, 1 right (p. 823)
		Rml::Vector2<double> m_fixed;              // the other side, where it stays while that drag moves this one
		double m_hidden = 0.0;   // what a middle-button drag changes: height in the top view, front in the rear view
		double m_roomLeft = 0.0; // the room's area within the view, in fractions across and down
		double m_roomRight = 1.0;
		double m_roomTop = 0.0;
		double m_roomBottom = 1.0;
		std::map<std::string, double> m_changed; // the values this gesture changed, by their channel.set keys
		int m_gesture = 0;
		int m_externalGesture = 0;           // the gesture of an Orbit Center or Radius control that moves the source
		Rml::Element* m_room = nullptr;      // the room's outline, a <curve>
		Rml::Element* m_lines = nullptr;     // overview lines, a <curve>
		Rml::Element* m_handle = nullptr;    // the position handle
		Rml::Element* m_left = nullptr;      // a stereo source's left handle
		Rml::Element* m_right = nullptr;     // its right one
		Rml::Element* m_effective = nullptr; // where the position plays, in overview mode
		Rml::Element* m_effectiveLeft = nullptr;  // where a stereo source's left side plays
		Rml::Element* m_effectiveRight = nullptr; // and its right side
		std::vector<Rml::Element*> m_speakers;
		std::vector<Rml::Element*> m_zones; // the four speaker zones of the Object Mode (p. 854)
		widgets::Listener m_listener{[this](Rml::Event& event) { listen(event); }};
	};

	void registerPannerView(RmlUi& rmlui);

	// The <panner> that an event's target is or is in, or null.
	Rml::Element* pannerViewAt(Rml::Element& target);

	// The panner's window (reference manual pp. 815-820): resources/ui/panner.rml's root, with the room from the top
	// and from the rear, the movement restriction, overview, orbit, counter shot and radius controls, and the speaker
	// buttons. Its restriction buttons light the one whose modifier key is held (p. 824). The app opens it with a
	// double click on a miniature view (p. 815) and calls show with the channel, and update with each project read and
	// its loads. It keeps only the channel and its destination, and fills the views again when the project was read
	// or changed or automation moves the pan or surround. A send's or cue send's panner
	// has the same window, without the bypass, and named over the views; a linked send's can't be changed. Use it on
	// the UI thread; the binding and the strings must outlive it.
	class PannerPanel final : private Rml::EventListener
	{
	public:
		PannerPanel(EngineBinding& binding, MeterReader& meters, const StringTable& strings, ProjectReads& reads,
			Rml::Element& root);
		~PannerPanel() override;
		PannerPanel(const PannerPanel&) = delete;
		PannerPanel& operator=(const PannerPanel&) = delete;
		PannerPanel(PannerPanel&&) = delete;
		PannerPanel& operator=(PannerPanel&&) = delete;

		// Which panner the window shows.
		void show(const PannerSource& source);
		// A project read, as project.get returned it, and the loads that count its answers and the channels'
		// channel.changed: fills the views again only when loads changed or show asked for it.
		void update(const engine::Json& project, uint64_t loads);

	private:
		void ProcessEvent(Rml::Event& event) override;
		void takeChannel(const engine::Json& project);
		void takeChannelControls(const engine::Json& project, const engine::Json& channel);
		void fill();
		PannerState stateOf() const;
		std::string stepKey() const; // what a gesture changes, as EngineBinding::sendStep names it
		void changePanner(const Rml::Event& event);
		void changeControl(Rml::Element& control, const Rml::Event& event);
		void sendPanner(engine::Json parameters, int gesture);
		void resetPanner();
		void clickSpeaker(Rml::Element& button, const Rml::Event& event);
		void toggleObjectZone(const std::string& zone);
		void setRestriction(const std::string& restriction);
		void heldKeys(const Rml::Event& event, bool down); // the modifier keys that are down (p. 824)
		void showRestriction();                      // lights the restriction button the keys name, or the chosen one
		void clickChannel(const Rml::Event& event);  // Mute, Solo, Read or Write (p. 821)
		void showChannel();                          // their state, and the meters of the channel's channels
		void readWriting(const engine::Json& lanes); // the lanes a write pass runs on (automation.writing, p. 872)
		bool writing() const;                        // one of the track's lanes runs a write pass now
		void drawMeters();
		void endMeters(); // the meters stop reading: the window shows none
		void setting(const std::string& key, const engine::Json& value);

		EngineBinding& m_binding;
		MeterReader& m_meterReader;
		const StringTable& m_strings;
		ProjectReads& m_reads;
		std::string m_stepOwner;
		Rml::ObserverPtr<Rml::Element> m_root;
		Rml::ObserverPtr<Rml::Element> m_document; // where the modifier keys' downs and ups arrive, for the buttons
		std::string m_restriction = "none";        // the restriction the buttons chose (p. 823)
		bool m_shift = false;                      // the modifier keys that are down (p. 824)
		bool m_ctrl = false;
		bool m_alt = false;
		std::optional<Subscription> m_settings;       // settings.changed: meter.fallback, which the meters fall back by
		Subscription m_reset;                         // project.reset: the channel may be gone
		Subscription m_automation;                    // automation.values: the pan or surround it plays may have moved
		std::optional<Subscription> m_writingChanged; // automation.writing: the track's write passes
		PannerSource m_source;
		std::string m_track;        // the name of a send's channel's track
		engine::Json m_channelData; // the channel as the last read or change gave it, not the whole project
		std::optional<engine::ChannelFormat> m_destination;
		bool m_hasPanner = false;
		bool m_channelSurround = false; // the channel has the surround panner itself, for its linked sends
		bool m_objectMode = false;
		bool m_stale = true;
		uint64_t m_loads = 0;
		uint64_t m_trackId = 0;        // the track of the channel, for its Read and Write (p. 821)
		std::vector<uint64_t> m_lanes; // the automation lanes of that track
		bool m_mute = false;           // the channel's Mute and Solo, Read and Write as the last read had them
		bool m_solo = false;
		bool m_read = false;
		bool m_write = false;
		std::set<uint64_t> m_writing;                   // the lanes a write pass runs on (automation.writing, p. 872)
		std::shared_ptr<std::vector<uint64_t>> m_shown; // the channels whose levels the meters show
		std::optional<Subscription> m_watch;            // the meters' once a frame
		std::vector<Rml::Element*> m_bars;              // the channel's level meters, one per channel
		std::vector<float> m_levels;                    // what they showed last, to fall back from
		std::chrono::steady_clock::time_point m_meterRead;
		float m_fallback = 20.0; // dB a second, the user setting meter.fallback (p. 1614)
		uint64_t m_changes = 0;  // what drawMeters changed, for the window's next frame
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
	};
}
