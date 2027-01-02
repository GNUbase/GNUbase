// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "engine/midi/harmony.h"
#include "ui/enginebinding.h"
#include "ui/stringtable.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Rml
{
	class Element;
}

// The chord editor's buttons and the chord assistants (reference manual pp. 1321-1329, 1357, 1372-1375), which the
// chord pads (chordpads.h) and the chord track's chord editor share. docs/features/chord-track.md and chord-pads.md
// describe them.
namespace gnubase::ui
{
	class GlobalEventLane;

	namespace chordassistant
	{
		// The string id of a pitch class's name, 0 (C) to 11.
		const char* noteNameId(int key);
		// The List assistant's algorithms and cadence types and the Circle of Fifths assistant's modes.
		widgets::Options algorithms(const StringTable& strings);
		widgets::Options cadenceTypes(const StringTable& strings);
		widgets::Options modes(const StringTable& strings);
		// The field for how many notes the chords share with the algorithm Common Notes (pp. 1324, 1328, 1373).
		std::string commonNotesRml(const StringTable& strings, const std::string& id);

		// The chord definition buttons, a row each of roots, types, tensions and bass notes, with the chord's lit; and
		// the chord that a press on one of them (an element with the attributes part and value) makes of a chord.
		std::string editorRml(const StringTable& strings, const engine::midi::ChordSymbol& chord);
		engine::midi::ChordSymbol pressed(engine::midi::ChordSymbol chord, const Rml::Element& button);

		bool isBlackKey(int pitch);
		// The keys of a keyboard (.chord-pads-keyboard) from a pitch up, a .chord-pads-key with its pitch each.
		std::string keysRml(int low, int count);

		// The name of a scale type: the user's (Musical Scale Setup, p. 1332) or the factory scale's translated. user
		// tells which.
		std::string scaleTitle(const StringTable& strings, engine::midi::ScaleType type);
		bool userNamed(engine::midi::ScaleType type);

		// A suggestion, a button with the attribute chord: an entry of a chordPads.assistant answer. Its tooltip has
		// the progressions that go on from it (p. 1325).
		std::string suggestionRml(const StringTable& strings, const engine::Json& entry, const std::string& extraClass);
		// The class that shows an entry's level.
		std::string levelClass(const engine::Json& entry);
		// What an assistant page, list, proximity or circle, shows of its chordPads.assistant answer. The Proximity
		// assistant shows the reference chord too.
		std::string pageRml(const StringTable& strings, const std::string& page, const engine::Json& answer,
			const std::string& reference);

		// The last three chords clicked show in bold (pp. 1325, 1327): puts one first, and marks their suggestions.
		void clicked(std::vector<std::string>& recent, const std::string& chord);
		void showRecent(Rml::Element& suggestions, const std::vector<std::string>& recent);
	}

	// The chord track's chord editor (#3372, reference manual pp. 1321-1329), a panel of the lower zone, for the chord
	// event selected on the chord track's lane: Go to Previous and Next Chord, Add Chord (after the last one, while it
	// is selected) and its pages: Editor, the chord definition buttons, and the Chord Assistant's List, Proximity,
	// Circle of Fifths and, for an event made from audio, Detected. A press on a chord assigns it to the event
	// (chord.set) and, with Acoustic Feedback and a track for auditioning, plays it until the button goes up. The List
	// and Proximity assistants' reference is the chord before the event; the List assistant's can also be the chords
	// around an undefined one. A context click on the Circle of Fifths makes the chord its key (Use as Origin). The
	// Editor page also has the keyboard display with the event's voicing, Activate MIDI Input, with which each chord
	// played on a MIDI input becomes the event's (chordPads.listen chordEvent) while the panel shows, and the text
	// field: Enter assigns the chord typed, Tab also goes on to the next event, which it adds after the last one (p.
	// 1322). While a scale event is selected on the scale lane instead, the panel edits that (p. 1331): a button or a
	// key of the keyboard chooses the root note, a button the scale, and the keyboard shows the scale's notes. Use it
	// on the UI thread; the binding must outlive it.
	class ChordEditorPanel final : private Rml::EventListener
	{
	public:
		// lane gives the chord track's lane, scaleLane its scale lane, or null while no project window shows one.
		ChordEditorPanel(EngineBinding& binding, const StringTable& strings, Rml::Element& element,
			std::function<GlobalEventLane*()> lane, std::function<GlobalEventLane*()> scaleLane);
		~ChordEditorPanel() override;
		ChordEditorPanel(const ChordEditorPanel&) = delete;
		ChordEditorPanel& operator=(const ChordEditorPanel&) = delete;
		ChordEditorPanel(ChordEditorPanel&&) = delete;
		ChordEditorPanel& operator=(ChordEditorPanel&&) = delete;

		// Follows the lane's selection; call it once per step.
		void update();

	private:
		void ProcessEvent(Rml::Event& event) override;
		void request();
		void show();
		// Shows a page of the assistant or, on the Detected page, the levels of the List assistant's suggestions.
		void ask(engine::Json parameters, const std::string& page);
		std::string detectedRml(const engine::Json& suggestions) const;
		void showAudioEvent();
		void setContent(const std::string& rml);
		// Shows the selected scale event (an event of chord.get's scales).
		void showScale(const engine::Json& event);
		// The keys of pitches on the keyboard display.
		void showKeyboard(const std::vector<int>& pitches);
		// Assigns the chord typed in the text field, with next also selecting the next event or adding one.
		void assignTyped(bool next);
		// Starts or ends Activate MIDI Input for the selected event.
		void listen(bool on);
		void press(const Rml::Element& target, int button);
		void pressScale(const Rml::Element& target);
		// Gives the selected event a chord or a scale and auditions it.
		void assign(const std::string& text);
		// The events of the lane that has the selected one: chord.get's events, or its scales.
		engine::Json events() const;
		// The selected event's index among them, or -1, and the defined chord before (-1) or after (1) it, or empty.
		int index() const;
		std::string neighbor(int step) const;
		Rml::Element* find(const std::string& id) const;
		std::string value(const std::string& id) const; // of a <select>

		EngineBinding& m_binding;
		const StringTable& m_strings;
		std::function<GlobalEventLane*()> m_lane;
		std::function<GlobalEventLane*()> m_scaleLane;
		Rml::ObserverPtr<Rml::Element> m_root;
		Rml::ObserverPtr<Rml::Element> m_document;      // for the mouse button going up outside the panel
		engine::Json m_chords = engine::Json::object(); // chord.get's
		uint64_t m_event = 0;                           // the selected chord or scale event, 0 for none
		bool m_scale = false;                           // it is a scale event
		std::string m_page = "editor";                  // or an assistant's: list, proximity, circle, detected
		bool m_highlight = false;                       // Highlight Suggestions from List Tab
		int m_origin = 0;                               // the Circle of Fifths' key, 0 C to 11 B
		std::vector<std::string> m_recent;              // the last three chords clicked in the assistant
		std::pair<uint64_t, std::string> m_audioEvent;  // the audio event named, and its name
		std::string m_content;                          // what the page shows
		std::pair<uint64_t, std::string> m_typed;       // the event and chord the text field shows, until typed over
		bool m_listening = false;                       // Activate MIDI Input
		int m_asked = 0;                                // only the latest question's answer is shown
		bool m_auditioning = false;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it went
		std::vector<Subscription> m_subscriptions;
	};
}
