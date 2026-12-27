// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/channelformat.h"
#include "engine/document/surroundpan.h"
#include "engine/engine.h"
#include "ui/enginebinding.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

// The panner's views (#188, docs/features/surround.md, reference manual pp. 815-829): the room from the top and from
// the rear, with the speaker buttons around it and the source's handles to drag.
namespace gnubase::ui
{
	class RmlUi;

	// What a <panner> shows: the destination's format and the channel's state in the panner.
	struct PannerState
	{
		engine::ChannelFormat destination = engine::ChannelFormat::Stereo;
		bool stereo = false; // a stereo channel has two handles, its sides, around its position
		double pan = 0.0;    // -1 left to 1 right
		engine::SurroundPan settings;
		engine::SpeakerStates speakers;
	};

	// The channel's speaker states (p. 829) as project.get shows them, all enabled where it says none.
	engine::SpeakerStates speakerStatesOf(const engine::Json& channel);

	// <panner>: the room from the top (view="top", the default) or from the rear (view="rear"), the speaker buttons
	// around it and the source's handle(s). Dragging a handle, or clicking in the room, moves the source and
	// dispatches a Change event with pan and front (top view) or pan and height (rear view), or height (top view)
	// and front (rear view) for a middle-button drag, and rotation for a stereo source that Orbit Center turns, plus
	// a gesture id, which the owner sends as channel.set's pan and surround in one undo step. The movement
	// restriction modifiers (p. 823) work while dragging: Shift scales the movement down, Ctrl/Cmd horizontal only,
	// Ctrl/Cmd+Shift vertical only, Alt/Opt the diagonal from bottom left to top right, Alt/Opt+Shift the other one;
	// the restriction attribute sets one without a key. In overview mode the handles are shown where they are even
	// outside the room, zoomed out, with a line to where they play. A double click bubbles up, for the owner to open
	// the panner's window.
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

	private:
		void listen(Rml::Event& event);
		void rebuild();                                          // the speaker buttons, for the destination's layout
		void layout();                                           // positions the buttons and handles
		Rml::Vector2<double> roomAt(const Rml::Event& event);    // the mouse in the room's coordinates
		Rml::Vector2<double> screenOf(double x, double y) const; // room coordinates to 0 to 1 across and down
		void press(const Rml::Event& event);
		void drag(const Rml::Event& event);
		void letGo();
		// held: the change belongs to a drag, whose gesture the view owns when gesture is 0; else it is a single
		// action or a control's gesture, which the control owns.
		void moveTo(double pan, double front, double height, double rotation, int gesture, bool held);
		void dispatch(int gesture);

		PannerState m_state;
		bool m_built = false; // rebuild() has made the destination's speaker buttons
		bool m_dragging = false;
		int m_button = 0;            // 0 left, 1 middle: which button drags
		bool m_relative = false;     // move by the mouse's delta from the press, as Jump to Positioning Handle does
		Rml::Vector2<double> m_at{}; // the source's displayed coordinates when the drag started
		Rml::Vector2<double> m_startMouse{}; // the mouse's room coordinates when the drag started
		double m_hidden = 0.0; // what a middle-button drag changes: height in the top view, front in the rear view
		std::map<std::string, double> m_changed; // the values this gesture changed, by their channel.set keys
		int m_gesture = 0;
		int m_externalGesture = 0;           // the gesture of an Orbit Center or Radius control that moves the source
		Rml::Element* m_room = nullptr;      // the room's outline, a <curve>
		Rml::Element* m_lines = nullptr;     // overview lines, a <curve>
		Rml::Element* m_handle = nullptr;    // the position handle
		Rml::Element* m_left = nullptr;      // a stereo source's left handle
		Rml::Element* m_right = nullptr;     // its right one
		Rml::Element* m_effective = nullptr; // where a handle outside the room plays, in overview mode
		std::vector<Rml::Element*> m_speakers;
		widgets::Listener m_listener{[this](Rml::Event& event) { listen(event); }};
	};

	void registerPannerView(RmlUi& rmlui);

	// The panner's window (reference manual pp. 815-820): resources/ui/panner.rml's root, with the room from the top
	// and from the rear, the movement restriction, overview, orbit, counter shot and radius controls, and the speaker
	// buttons. The app opens it with a double click on a miniature view (p. 815) and calls show with the channel, and
	// update with each project read. Use it on the UI thread; the binding must outlive it.
	class PannerPanel final : private Rml::EventListener
	{
	public:
		PannerPanel(EngineBinding& binding, ProjectReads& reads, Rml::Element& root);
		~PannerPanel() override;
		PannerPanel(const PannerPanel&) = delete;
		PannerPanel& operator=(const PannerPanel&) = delete;
		PannerPanel(PannerPanel&&) = delete;
		PannerPanel& operator=(PannerPanel&&) = delete;

		// Which channel's panner the window shows.
		void show(uint64_t channel);
		// A project read, as project.get returned it: fills the views again if the channel is in it.
		void update(const engine::Json& project);

	private:
		void ProcessEvent(Rml::Event& event) override;
		void fill();
		PannerState stateOf(const engine::Json& channel) const;
		void changePanner(Rml::Element& view, const Rml::Event& event);
		void clickSpeaker(Rml::Element& button, const Rml::Event& event);
		void setRestriction(const std::string& restriction);

		EngineBinding& m_binding;
		ProjectReads& m_reads;
		std::string m_stepOwner;
		Rml::ObserverPtr<Rml::Element> m_root;
		Subscription m_reset; // project.reset: the channel may be gone
		uint64_t m_channel = 0;
		engine::Json m_project;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
	};
}
