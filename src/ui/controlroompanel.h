// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/enginebinding.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <memory>
#include <string>
#include <vector>

namespace gnubase::ui
{
	// The Control Room panel (#191, docs/features/control-room.md, reference manual pp. 520-528): the control room in
	// the right zone of the project window and of the mixers, which the reference's Show/Hide Right Zone shows. A
	// section per channel that plays something, the control room channel first, which also has its signal meter, then
	// the speakers of the main mix with the Channels section's solos (pp. 524-525), the phones and the project's cue
	// channels. Each channel's section has its switch, its source, which lights an indicator while that source sends
	// signal, and its level; the control room channel's also its dim and listen switches, the monitor it plays on, its
	// downmix preset, its click with its level and pan, the Ref button, its dim volume and reference level and the
	// listen mode with the listen bus's level and dim, the phones' its listen and its click, and a cue channel's its
	// talkback and click with their levels and pan (pp. 524-528). A section per external input and one for the talkback
	// have their Input Gain and Phase (pp. 529-530), the talkback also its Talk switch, its Dim Cues and its Talk Dim.
	// A control names the channel it changes with room-type, room-number and room-field, as the Control Room window's
	// do, and sends controlRoom.set or controlRoom.setChannel, a drag's steps without saving them; the listen bus's
	// level and dim are the user's settings, which the panel sets and follows with settings.changed. It shows what
	// every controlRoom.changed carries, the control room itself, and follows controlRoom.meters, whichever client
	// changed the control room. The project, for the cue mixes and the main mix's speakers, it reads only as they come
	// and go, through the reads its views share. Disabled, the panel offers to enable it. Use it on the UI thread; the
	// binding must outlive it.
	class ControlRoomPanel final : private Rml::EventListener
	{
	public:
		ControlRoomPanel(EngineBinding& binding, const StringTable& strings, Rml::Element& element);
		~ControlRoomPanel() override;
		ControlRoomPanel(const ControlRoomPanel&) = delete;
		ControlRoomPanel& operator=(const ControlRoomPanel&) = delete;
		ControlRoomPanel(ControlRoomPanel&&) = delete;
		ControlRoomPanel& operator=(ControlRoomPanel&&) = delete;

	private:
		void ProcessEvent(Rml::Event& event) override;
		// Reads the project, for the cue mixes and the main mix's speakers, which the views share (ProjectReads).
		void readProject();
		// Asks the engine for the control room, once at the start: controlRoom.changed brings it from then on.
		void askRoom();
		// Reads the user settings the panel sets, the listen bus's level and dim, once at the start and as
		// settings.changed brings them.
		void readSettings();
		void show();
		void showMarkup(const std::string& markup);
		void showMeters(const engine::Json& readings);
		void send(const std::string& command, const engine::Json& parameters);
		void message(const std::string& text);

		EngineBinding& m_binding;
		const StringTable& m_strings;
		Rml::ObserverPtr<Rml::Element> m_root;
		engine::Json m_room = engine::Json::object();     // the control room, as shown: controlRoom.get's and changed's
		engine::Json m_project = engine::Json::object();  // project.get's, for the main mix's speakers
		engine::Json m_settings = engine::Json::object(); // the user settings the panel sets, by key
		std::string m_shown;                              // the sections' markup shown
		bool m_showing = false;                           // the controls are being set: a change isn't the user's
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it went
		std::vector<Subscription> m_subscriptions;
	};
}
