// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/clickpatterneditor.h"
#include "ui/enginebinding.h"
#include "ui/timeformat.h"

#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Rml
{
	class Element;
}

// The transport controls (#90): the transport bar, the transport panel and the time display window.
// docs/features/transport-bar.md describes them.
namespace gnubase::ui
{
	// Runs a command, the engine's or the UI's, with its parameters as a key would (KeyCommands::run).
	using RunCommand = std::function<void(const std::string& command, const engine::Json& parameters)>;
	// Ends a command that runs while its button is held, as its key going up would (KeyCommands::release).
	using ReleaseCommand = std::function<void(const std::string& command)>;
	// Checks that a control can run the command with its parameters: throws std::invalid_argument if it can't
	// (KeyCommands::check).
	using CheckCommand = std::function<void(const std::string& command, const engine::Json& parameters)>;

	// Drives the transport controls in an element and follows the transport, the project's tempo and signature and the
	// time formats through the engine binding. The element's markup says what each control is:
	//
	//   command="transport.toggle" parameters='{"setting": "cycle"}'
	//                                a button that runs the command with the parameters (default none)
	//   hold                         with command: runs it when the mouse button goes down on it and ends it when the
	//                                button goes up, as a key held would, e.g. Forward, which winds while held
	//   state="cycle"                checked while the transport's value is true: cycle, punchIn, punchOut,
	//                                preRoll, postRoll, metronome, playing or recording
	//   waiting="recordWaiting"      the state class .waiting while the transport's value is true: Record while a
	//                                recording waits for the end of the pre-roll or the punch in (#2039)
	//   time="position|left|right|length|preRollAmount|postRollAmount" format="primary|secondary|timeDisplay"
	//                                the project cursor, a locator, the locator range or the pre-roll and post-roll
	//                                amounts (lengths from the left and the right locator) in the time format of that
	//                                slot (default primary); a <textdisplay> takes a position or length typed into it,
	//                                and the mouse wheel moves it by a beat (bars and beats), a frame (timecode,
	//                                user frames) or a second. Those in the slot timeDisplay follow ui.timeDisplay:
	//                                only the beat in its bar with beatCountOnly, and the state class size-0 to
	//                                size-4 of its size. Each has the state class of its format, such as
	//                                format-barsBeats, for the stylesheets to give it the format's width
	//   field="tempo"                a <valuefield> with Current Tempo in BPM (ui::currentTempo): the fixed tempo,
	//                                or in tempo track mode the tempo at the project cursor, also while playing,
	//                                which it changes on the tempo event at or before the cursor (reference manual p.
	//                                1446); a drag or a run of wheel turns on it sets the tempo once, at its end, one
	//                                undo step
	//   field="signature"            a <textdisplay> with the first time signature, "4/4"
	//   field="tempoTrack"           a button that switches between fixed tempo and tempo track mode (Activate Tempo
	//                                Track), checked in tempo track mode
	//   field="autoQuantize"         a button that switches the project's auto quantize (quantize.set autoQuantize,
	//                                reference manual p. 353), checked while it is on (quantize.get, quantize.changed)
	//   field="countIn"              a button that switches metronome.set countIn.enabled, following metronome.changed
	//   field="constrainLatency"     a button that switches Constrain Delay Compensation (the user setting
	//                                audio.constrainLatency, reference manual pp. 306, 994), checked while it is on
	//   field="clickPattern"         the signature and click count at the cursor; opens the Click Pattern Editor
	//   field="tap"                  Tap Tempo: clicks on it in time set the tempo (tempo.tap, by the user setting
	//                                transport.tapTempoMode) once they stop for two seconds; meanwhile the tempo
	//                                fields show the tapped tempo, it has the state class .tapping, and each tap shows
	//                                where the tempo goes (tapTempoMessage) in the document's
	//                                notification.tap-tempo-message elements (p. 1455)
	//   menuitem slot="primary" format="seconds"
	//                                anywhere in the document: picks the slot's time format, checked while it has it
	//   menuitem tap-mode="cursor"   anywhere in the document: picks the Tap Tempo Mode (transport.tapTempoMode, p.
	//                                1458), checked while the setting has it; transport.rml puts them in Tap Tempo's
	//                                context menu
	//   option="beatCountOnly"       anywhere in the document: checked while ui.timeDisplay has it
	//
	// The primary time format is the project's (project.set timeFormat, reference manual p. 317), the others are the
	// user setting ui.timeFormats, so every transport control shows the same. Use it on the UI
	// thread; the engine and the binding must outlive it. If the element goes, it shows nothing more.
	// The tempo that taps at these times (seconds, in order) beat: the average of the times between them, 1 to 999
	// BPM. None for fewer than two taps.
	std::optional<double> tappedTempo(const std::vector<double>& taps);

	// How long a pause between a time display's wheel turns forgets the fractions of a step they added up, 1 s. Tests
	// lengthen it so that slow sanitizer runs keep turns together that the test sends together.
	std::chrono::milliseconds& wheelFractionPause();

	// The message that taps on Tap Tempo show (reference manual p. 1455): where the tempo they beat goes by the Tap
	// Tempo Mode (transport.tapTempoMode), in the tempo mode, with or without a selection, playing or stopped, as
	// tempo.tap applies it. Its text comes from the string table (transport.tapTempo*).
	std::string tapTempoMessage(
		const StringTable& strings, const std::string& mode, bool tempoTrackActive, bool selection, bool playing);

	class TransportControls final : private Rml::EventListener
	{
	public:
		// Throws std::invalid_argument for a control in the element whose parameters aren't a JSON object, or whose
		// command and parameters check refuses (#446).
		TransportControls(engine::Engine& engine, EngineBinding& binding, const StringTable& strings,
			Rml::Element& root, RunCommand run, ReleaseCommand release = {}, const CheckCommand& check = {});
		~TransportControls() override;
		TransportControls(const TransportControls&) = delete;
		TransportControls& operator=(const TransportControls&) = delete;
		TransportControls(TransportControls&&) = delete;
		TransportControls& operator=(TransportControls&&) = delete;

		// What a button with hold runs when its mouse button goes down, as a key going down does (KeyCommands::start):
		// the command then goes on until the button is released. Without it, run does that, once.
		void holdWith(RunCommand start) { m_start = std::move(start); }
		// Ends what a button held runs, as the mouse button going up does, e.g. when the window loses the focus.
		void releaseHeld() { release(); }

		// A tap on Tap Tempo, as a click on field="tap" is one.
		void tap();

		// Starts editing a display as a double click does: left, right, position, length (by their time attribute,
		// the primary one) or tempo or signature. False if the element has none that shows.
		bool edit(const std::string& field);

		// The time format of a slot (primary, secondary, timeDisplay), and changing it: the primary one in the
		// project, the others in ui.timeFormats.
		TimeFormat format(const std::string& slot) const;
		void setFormat(const std::string& slot, TimeFormat format);
		// Switches the primary and secondary formats.
		void exchangeFormats();

		// The time display window's options, in ui.timeDisplay: Show Beat Count Only on or off, and its size, 0 to 4,
		// changed by steps. onSize hears of a new size, e.g. to give the window that size's preset: of each resize, and
		// of a size that the setting changes to once it was read. Not of the size read first, which the window opened
		// at and the user may have sized it away from since, nor of the other options, such as Show Beat Count Only
		// (#569).
		void toggleBeatCountOnly();
		void resize(int steps);
		int size() const { return m_size; }
		void onSize(std::function<void(int size)> sized) { m_sized = std::move(sized); }
		// shown hears once when the controls show the project: the engine answered their first queries, of the
		// project, the transport and the time formats. Before, they show their defaults. At once if they show it.
		void onShown(std::function<void()> shown);
		// Where the project window's selection starts, in ticks, which Tap Tempo hands tempo.tap as its selection.
		void followSelection(std::function<std::optional<int64_t>()> start) { m_selectionStart = std::move(start); }

	private:
		void ProcessEvent(Rml::Event& event) override;
		void listen(bool on);
		bool alive() const { return static_cast<bool>(m_root); }
		std::vector<Rml::Element*> all(const std::string& selector) const; // in the root
		void requestProject();
		void requestQuantize();
		void requestMetronome();
		void followLink(const engine::Json& link); // link.get
		void followSync(const engine::Json& sync); // sync.get
		time::TimeSignature clickSignature() const;
		std::vector<int> clickAccents(time::TimeSignature signature) const;
		// The bar of the signature event in force at the cursor, when it has a click pattern of its own (reference
		// manual p. 322), and that pattern; the editor then edits it.
		std::optional<std::pair<int64_t, std::vector<int>>> clickEvent() const;
		std::vector<int> cursorAccents() const; // the click pattern at the cursor: its event's or its signature's
		// The open editor's accents again from what it edits, the event's own pattern or the signature's, after a
		// metronome or project answer or event: an undo, a refused edit or another client's change.
		void takeEditedAccents();
		bool showClickPattern();
		void openClickPattern();
		void followTransport(const engine::Json& status, engine::RequestId request = 0);
		void followFormats(const engine::Json& formats);
		void followTimeDisplay(const engine::Json& options, engine::RequestId request);
		// Whether an answer or event that the request (0 for none) caused is older than the newest change sent.
		static bool older(engine::RequestId request, engine::RequestId sent);
		// Sends a change of the transport that a wheel turn made, which the next turn goes on from (m_sentTransport).
		void sendTransport(const std::string& command, const engine::Json& parameters);
		void saveTimeDisplay();
		void answered(); // one of the first queries
		void changed(Rml::Element& element, const std::string& text);
		void wheel(Rml::Element& element, float delta);
		void wheelTempo();
		void endTempoGesture(bool read = true);
		void endTap();
		void followTapMode(const engine::Json& mode);
		void followUserFrames(const engine::Json& rate); // transport.userFramesPerSecond
		void release();
		void show();      // everything
		bool showTime();  // the displays with times, e.g. once a frame while playing; whether one's text changed
		bool showTempo(); // the tempo fields, also once a frame while playing; whether one's text changed
		int64_t samples(double seconds) const;
		// preRollAmount or postRollAmount, and where the amount is measured from: the left or the right locator.
		static bool isAmount(const std::string& time) { return time == "preRollAmount" || time == "postRollAmount"; }
		double amountStart(const std::string& time) const;

		engine::Engine& m_engine;
		EngineBinding& m_binding;
		const StringTable& m_strings;
		RunCommand m_run;
		RunCommand m_start;
		ReleaseCommand m_release;
		Rml::ObserverPtr<Rml::Element> m_root;
		Rml::ObserverPtr<Rml::Element> m_document;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for the binding's answers after it went

		TimeContext m_time;
		engine::Json m_status = engine::Json::object(); // as transport.get returns it
		int64_t m_position = 0;                         // the cursor, in samples
		std::map<std::string, TimeFormat> m_formats;    // by slot
		bool m_loading = false;
		bool m_stale = false;
		bool m_beatCountOnly = false;
		int m_size = 1;
		bool m_displayRead = false;              // ui.timeDisplay was read or changed
		engine::RequestId m_sentDisplay = 0;     // the newest change of it that was sent
		engine::RequestId m_sentTransport = 0;   // the newest change of the transport that a wheel turn sent
		engine::RequestId m_sentRoom = 0;        // the newest control room level change that was sent
		const Rml::Element* m_wheelOn = nullptr; // the display the wheel turned last
		std::chrono::steady_clock::time_point m_wheelAt;
		double m_wheelRest = 0.0; // of its turns that didn't make a whole step yet
		std::function<void(int)> m_sized;
		int m_unanswered = 6; // of the first queries that onShown waits for
		bool m_projectRead = false;
		std::function<void()> m_shown;
		std::string m_holding; // the command of the button held

		// A gesture on the tempo field: a drag, or wheel turns until a pause. It sets the tempo at its end.
		enum class Gesture : uint8_t
		{
			None,
			Drag,
			Wheel,
		};
		Gesture m_gesture = Gesture::None;
		std::optional<float> m_tempo; // where the gesture took it
		std::optional<float> m_sent;  // what the gesture's end set, until the project's tempo is read again
		std::chrono::steady_clock::time_point m_wheeled;
		std::optional<Subscription> m_wheelPause;
		bool m_tempoTrackActive = false;
		bool m_autoQuantize = false;          // quantize.get's autoQuantize
		bool m_countIn = false;               // metronome.get's countIn.enabled
		bool m_constrainLatency = false;      // audio.constrainLatency
		bool m_constrainLatencyKnown = false; // from settings.changed, which the first read must not undo
		bool m_externalSync = false;          // sync.get's sources.externalSync
		std::string m_syncRate;               // and its status.frameRate, empty while playback isn't locked
		bool m_link = false;                  // link.get's enabled
		uint64_t m_linkPeers = 0;             // and its peers
		engine::Json m_clickPatterns = engine::Json::array();
		engine::Json m_room = engine::Json::object(); // controlRoom.get's state
		bool m_showRoomVolume = true;                 // audio.controlRoomShowVolume
		ClickPatternEditor m_clickEditor{m_binding, m_strings};
		std::vector<double> m_taps;     // when Tap was clicked, by RmlUi's clock, in seconds
		std::string m_tapMode = "auto"; // transport.tapTempoMode
		bool m_userFramesKnown = false; // transport.userFramesPerSecond changed since it was asked for
		std::optional<Subscription> m_tapPause;
		std::function<std::optional<int64_t>()> m_selectionStart;

		std::vector<Subscription> m_subscriptions;
		std::optional<Subscription> m_playback; // while playing
	};

	// Rewind and Forward, and their fast variants, while their key or button is held (reference manual pp. 297,
	// 300): start moves the project cursor by the step at once, as a click does, and after a moment winds on at four
	// steps a second until stop. It sends transport.locate with a distance each frame; step returns whether it
	// winds, for Shell::eachStep. Each key or button winds as its own: stopping one leaves the others that are still
	// held winding, the one started last first, also those of one command, such as Num+ and the Forward button (#566).
	// Use it on the UI thread; the binding must outlive it.
	class Winding
	{
	public:
		explicit Winding(EngineBinding& binding) : m_binding(binding) {}

		void start(const std::string& id, double seconds); // the step: negative to rewind
		void stop(const std::string& id);
		void stopAll() { m_winds.clear(); }
		bool step();

	private:
		using Clock = std::chrono::steady_clock;

		EngineBinding& m_binding;
		std::vector<std::pair<std::string, double>> m_winds; // the steps of those held, the newest last
		Clock::time_point m_last;                            // until when it wound
	};
}
