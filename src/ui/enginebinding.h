// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"

#include <RmlUi/Core/Element.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

// The UI-engine binding (#50): user actions go to the engine as commands, and the UI's state follows the engine's
// events and, for values that change faster than the UI draws, what it reads once a frame. docs/features/
// ui-engine-binding.md has the reasoning.
namespace gnubase::ui
{
	class EngineBinding;

	// The channel that an output or a send to an object reaches (engine::routedObject): a slot's own channel, or
	// the object itself.
	engine::Json routedObject(const engine::Json& project, const engine::Json& destination);

	// The format of a channel's output destination (an output bus or a group or effect channel), or none.
	std::optional<engine::ChannelFormat> destinationFormatOf(const engine::Json& project, const engine::Json& channel);

	// The panner a channel plays (engine::channelPannerFor): the one its routing gives it, or the format converter
	// where the channel chose it. None for mono into mono, a channel wider than stereo, nor without a destination.
	engine::Panner pannerOf(const engine::Json& project, const engine::Json& channel);

	// Whether a channel's Channel Panner submenu offers a choice (engine::channelPannerChoosable).
	bool channelPannerChoosable(const engine::Json& project, const engine::Json& channel);

	// Whether a history.changed announces a change that is all in events of these names: the engine names the events
	// of a command's step ("events"), and a view that follows them itself, or shows nothing that they change, needn't
	// read the project again, e.g. for each step of a fader drag (#1881). False for undo, redo and the history's other
	// changes, which name none.
	bool changedOnly(const engine::Event& historyChanged, std::initializer_list<std::string_view> names);

	// Puts the channel that a channel.changed brings into a project as project.get returned it, in place of the one
	// with its id: project.get shows channels the same way. Returns the channel's place in the project's channels, or
	// null if it has none of that id, e.g. a project read before the channel was added. A view that keeps the project
	// follows the channels' changes so, without reading the project again (changedOnly). With before, the channel as
	// the project had it goes there.
	engine::Json* takeChannel(
		engine::Json& project, const engine::Event& channelChanged, engine::Json* before = nullptr);

	// Puts the bus that a bus.changed, bus.volume.changed or bus.sections.changed brings into a project as project.get
	// returned it, in place of the one with its id: project.get shows busses the same way. Returns the bus's place in
	// the project's busses, or null if it has none of that id.
	engine::Json* takeBus(engine::Json& project, const engine::Event& busChanged);

	// The channel.changed of a step, kept until the step's history.changed tells whether it changed only channels
	// (#1881). Only then may a view put them into the project it read: a step that changed more is read again, and its
	// channels alone could name what the project doesn't have yet, such as the new channel of a track.add that routes
	// the selected tracks into it, which a routing list would show as none and send back.
	class ChannelSteps
	{
	public:
		void keep(const engine::Event& channelChanged) { m_kept.push_back(channelChanged); }
		// Of a history.changed or project.reset: the kept events, in the order they came, if the step changed only
		// those names (changedOnly); none otherwise. Either way they go. names: what counts as a channel, e.g. the
		// mixer also keeps bus.changed and bus.volume.changed, for the busses' names, ports and faders.
		std::vector<engine::Event> settle(
			const engine::Event& changed, std::initializer_list<std::string_view> names = {"channel.changed"});

	private:
		std::vector<engine::Event> m_kept;
	};

	// Whether a channel changed only in its levels or sends (volume, pan, MIDI volume and pan, sends), as each step of
	// a fader, panner or send drag changes it (#1881). False if either isn't a channel.
	bool levelsOnly(const engine::Json& before, const engine::Json& after);

	// Whether a freeze locks a track's monitor and record enable buttons: the track is frozen, or it is a MIDI track
	// that plays into a channel whose track is frozen (reference manual p. 220, the engine's lockedByFreeze).
	bool lockedByFreeze(const engine::Json& project, uint64_t track);

	// For a view that shows no channel, but what comes from channels: the pool shows which clips the sampler tracks
	// and drum pads play, a drum editor which pitches the drum pads play. It keeps each step's channel.changed and
	// the channels as they were, and tells at the step's history.changed whether the step changed only channels, and
	// of them only levels and sends (#1881), or only busses' volumes (bus.volume.changed), which no channel shows.
	// The view needn't ask again then, also not during a drag; after any other channel-only step, such as Reset Pad,
	// it does. A channel it hasn't seen in a channel.changed or a project read counts as changed.
	class LevelSteps
	{
	public:
		void keep(const engine::Event& channelChanged) { m_kept.push_back(channelChanged); }
		// The channels of a project.get answer.
		void read(const engine::Json& project);
		// Of a history.changed or project.reset.
		bool levelsOnly(const engine::Event& changed);

	private:
		std::vector<engine::Event> m_kept;
		std::map<uint64_t, engine::Json> m_channels; // as the last channel.changed of each brought it
	};

	// The project reads of the views that read the whole project (project.get) after a change (#625, #378, #1880):
	// those that ask while the binding hands on the same answer or event share one project.get. One asked later, while
	// that read is out, gets the next one, sent once it is answered, as what it asked for may have changed after the
	// read went out. So does one asked after the binding sent a command that may change the project
	// (EngineBinding::changesSent), whose change the read out doesn't have. Use it on the UI thread. The binding has
	// the one that its views share (EngineBinding::projectReads); it must outlive any other.
	class ProjectReads
	{
	public:
		explicit ProjectReads(EngineBinding& binding) : m_binding(binding) {}

		// Calls done with project.get's result once a read answers that was sent while the binding handed on what it
		// hands on now (EngineBinding::handed) and after every command sent so far that may change the project, or
		// later.
		void read(std::function<void(const engine::Result&)> done);

	private:
		void send();

		EngineBinding& m_binding;
		bool m_loading = false;
		uint64_t m_sentAt = 0;        // EngineBinding::handed() when the read out was sent
		uint64_t m_changesBefore = 0; // EngineBinding::changesSent() then
		std::vector<std::function<void(const engine::Result&)>> m_current; // waiting for the read out
		std::vector<std::function<void(const engine::Result&)>> m_next;    // for the next one
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);      // for answers that come after it went
	};

	// A handler that the binding calls while the subscription exists. Subscriptions must not outlive their binding.
	class Subscription
	{
	public:
		Subscription(Subscription&& other) noexcept;
		Subscription& operator=(Subscription&& other) noexcept;
		Subscription(const Subscription&) = delete;
		Subscription& operator=(const Subscription&) = delete;
		~Subscription();

	private:
		friend class EngineBinding;

		Subscription(EngineBinding& binding, uint64_t id) : m_binding(&binding), m_id(id) {}
		void end() noexcept;

		EngineBinding* m_binding = nullptr;
		uint64_t m_id = 0;
	};

	// The step of a change of a quick control's parameter, a slot as quickControl.list and quickControl.globalList
	// return it, to a number or the text of an option: a parameter.set, which the binding lets go of and counts from
	// the playing value as every other control's. None for a slot without a parameter.
	engine::Json quickControlStep(const engine::Json& slot, const engine::Json& value);

	// The UI's connection to the engine, used on the UI thread only. It goes through an engine client named "ui",
	// so the UI can do nothing that MCP and Lua can't, and its commands show in the command log (engine.commandLog).
	class EngineBinding
	{
	public:
		// woken is called on the engine's thread when results or events start to wait for update(), once until
		// update() runs, e.g. Shell::wake. It must be quick, must not block and must not call the engine or the
		// binding. handled is called in update(), once, when results or events reached handlers there (a command's
		// done, onResult's or on's handlers): they may have changed what any window shows, so the app draws every
		// window then (Shell::requestRender).
		explicit EngineBinding(
			engine::Engine& engine, std::function<void()> woken = {}, std::function<void()> handled = {});
		~EngineBinding();
		EngineBinding(const EngineBinding&) = delete;
		EngineBinding& operator=(const EngineBinding&) = delete;
		EngineBinding(EngineBinding&&) = delete;
		EngineBinding& operator=(EngineBinding&&) = delete;

		// Sends a command. done runs in update() with its result; without done, a failure is logged. A command that
		// isn't a query sends the steps that wait (sendStep) first, so that it comes after them, as the user did them.
		// Returns its request id, which its events carry. A change of what automation can write (channel.set, bus.set
		// and parameter.set, also in a history.transaction) is a click or a choice, whose control is let go at once:
		// it goes with released, so that no write pass waits for the control (#2873).
		engine::RequestId send(std::string command, engine::Json parameters = engine::Json::object(),
			std::function<void(const engine::Result&)> done = {});

		// Sends a command, like send, but not the steps that wait first: for state that isn't the project, such as
		// transport.setSelection, which the UI keeps current while a drag's steps wait, and which no undo step or
		// project change depends on, or editor.inPlace without tracks, which only lists the open in-place editors.
		engine::RequestId sendState(std::string command, engine::Json parameters = engine::Json::object(),
			std::function<void(const engine::Result&)> done = {});

		// Sends a command, like send, for a view that asks again and again, e.g. once a second: done's run doesn't
		// make every window draw, so done asks for a draw itself when it changed what an element shows
		// (Rml::Context::RequestNextUpdate(0)), and an idle UI stays idle. onResult's handlers still draw every window.
		void sendQuietly(std::string command, engine::Json parameters, std::function<void(const engine::Result&)> done);

		// Sends a query, like send, that what the user does next waits for (afterAwaited): e.g. snap.zeroCrossings,
		// which moves a selection range's edges before an edit of the range runs (#1086). settle waits for its result,
		// and for what its done sends, as for a command that isn't a query.
		engine::RequestId sendAwaited(
			std::string command, engine::Json parameters, std::function<void(const engine::Result&)> done);

		// Runs run now, or while queries sent with sendAwaited are out, once they are answered, after their dones: what
		// the user does goes in the order they did it, e.g. Delete right after a range is drawn, and an undo after it.
		// What a held one runs itself runs at once, unless an awaited query is out again.
		void afterAwaited(std::function<void()> run);
		// Whether afterAwaited holds anything.
		bool holding() const { return !m_held.empty(); }
		// Runs what afterAwaited holds now, without waiting for the answers: e.g. once awaitHeld timed out.
		void releaseHeld();
		// Hands on results and events, as update() does, until afterAwaited holds nothing, for at most timeout; unlike
		// settle, it doesn't wait for other commands out, such as those that the held ones send. Returns false if
		// something is still held then.
		bool awaitHeld(std::chrono::milliseconds timeout);

		// Sends document commands ({"command", "parameters"} each) as a step of a value widget's gesture (the
		// "gesture" parameter of its change event, ui/widgets.h): a history.transaction named description whose merge
		// key is what the gesture changes (e.g. "mixer 3 channel 5 volume") and the gesture, so that a drag, wheel
		// turns or a held arrow key are one undo step. With gesture 0 the commands are a step of their own. The steps
		// of one thing go one at a time (#716): while one is in flight the next waits, and a newer step of the same
		// gesture replaces the one waiting, so that a fast drag sends its newest value whenever the engine has answered
		// instead of piling up commands. done runs for every step sent; a step replaced before it was sent is dropped
		// with its done. A step sends other keys' older waiting steps first, including other views' steps, so switching
		// controls keeps their input and undo order. shown, unless null, is what the control shows
		// once the engine took the step, kept with the record of what's steps for shown(): an object's members are
		// merged into what the record keeps (a JSON merge patch), e.g. one per event that the step changes, anything
		// else replaces it. A step sent while none of what's is out and a project read after the last one that the
		// engine took is in starts what the record keeps afresh (#1550). merge, unless empty, names the merge key
		// instead of what, for steps whose record what is shared by things that undo apart, such as the info line's
		// fields for each selection of events.
		// The engine takes the control for held until the gesture ends (gestureEnded); a step without a gesture lets go
		// at once. The first step of a gesture carries the values that automation plays for what it changes, which the
		// controls show, as from: linked channels then move by as much as the control did, not from its static value.
		void sendStep(int gesture, const std::string& what, std::string description, engine::Json commands,
			std::function<void(const engine::Result&)> done = {}, const engine::Json& shown = nullptr,
			const std::string& merge = {});

		// A gesture has ended: the controls that its steps moved are let go (automation.release), after the steps and
		// in their undo step, so that a write pass punches out in Touch mode and writes again after a jump (#2873).
		// Nothing if the gesture's steps changed nothing that automation can write.
		void endGesture(int gesture);
		// A value widget's gesture has ended, also as the widget goes: endGesture of every binding, as no two widgets'
		// gestures have the same number.
		static void gestureEnded(int gesture);

		// The channel or bus JSON to take a key's value from to show it (#2874): what the automation plays at the
		// project cursor, if it moves controls of that key (the engine's automation.values), else channel itself, with
		// the static value. The key is a top one of project.get's channel, e.g. "volume" or "eq". Valid until the next
		// update().
		const engine::Json& playing(const engine::Json& channel, const std::string& key) const;
		// What the automation plays for one parameter of a channel, by its target as parameter.list names it.
		std::optional<double> playing(uint64_t channel, const engine::Json& target) const;
		// A quick control slot as quickControl.list and quickControl.globalList return it, with the value and text that
		// the automation plays for its parameter, on whichever track that is, in place of the static ones (#2985).
		engine::Json playingSlot(engine::Json slot) const;
		// Whether the automation.values handed on now changed what automation plays on the channel of one of the slots.
		bool movedSlots(const engine::Json& slots) const;
		// The keys of a channel or bus whose playing values changed with the automation.values handed on now, or came
		// or went; "values" among them if any target's did.
		const std::set<std::string>& moved(uint64_t channel) const;

		// Whether steps of what (sendStep) are in flight or waiting. Until they aren't, the engine's values for what
		// are older than the control that sent them, so a view leaves the control as it is (#716); the engine's
		// events for the last step, and its value then, come after.
		bool sending(const std::string& what) const;

		// How many results and events update() has handed on, counting the one being handed on: a view that shows
		// what an answer said later, rather than in its handler, keeps this with it to ask ahead().
		uint64_t handed() const { return m_handed; }

		// How many commands that may change the project the binding has sent, all but queries and sendState's: a
		// project read sent before one of them doesn't have its change (ProjectReads).
		uint64_t changesSent() const { return m_changesSent; }

		// Whether the control that sends the steps of what is ahead of the engine's answer that update() handed on as
		// handed() returned read: a step of it is on its way, or the engine announced the last one that it took after
		// that answer, with its first event (with its answer if it announced none), so that a view that takes the
		// step's events into what it shows, e.g. channel.changed, isn't ahead of the step (#1881). A refused step
		// changes nothing, so it doesn't count. Once what's last step is answered and a
		// project read (project.get) answered after it was handed on, such as the one after its history.changed, and no
		// other is out, its record goes away in the next update(), so it is ahead of no answer from then on; a failed
		// read doesn't count. So records go only while some view reads the project, as the event display does: a
		// binding without one keeps them for the session, and a view that asks about another query's answer may find
		// the record gone before that query answers again.
		bool ahead(const std::string& what, uint64_t read) const;

		// What the steps of what showed (sendStep's shown) while the control is ahead of read, else null: a view shows
		// it instead of the older value that read has, also after it showed another channel or event in the same
		// control meanwhile (#1421). It goes with the record, so a session keeps none for every control it touched
		// (#1471). Valid until the next sendStep or update().
		const engine::Json* shown(const std::string& what, uint64_t read) const;

		// A name for one view to begin the whats of its steps with, e.g. "mixer 3 ", a new one for each call. Views
		// that show the same value, such as two mixers and the inspector, send their steps under names of their own,
		// so only the view whose control sends leaves that control as it is, and the others show each step the engine
		// took (#716).
		std::string stepOwner(const std::string& view) { return view + " " + std::to_string(++m_owners) + " "; }

		// How many commands of that name were sent and their results not handed on yet, e.g. for tests of how many
		// queries a view keeps open.
		size_t waiting(const std::string& command) const;
		// The same for commands of any name: none once the UI has every answer it asked for.
		size_t waiting() const { return m_waiting.size(); }

		// Sends the steps that wait (sendStep) and hands on results and events, as update() does, until no command that
		// isn't a query, nor a query sent with sendAwaited, is out, including those that the dones send: e.g. so that
		// what a user script ran through the UI is in the script's undo step (docs/features/scripts.md). Returns false
		// if they are still out after the timeout.
		bool settle(std::chrono::milliseconds timeout);

		// The project reads that this binding's views share.
		ProjectReads& projectReads() { return m_projectReads; }

		// Calls handler in update() with every event of that name while the subscription exists.
		[[nodiscard]] Subscription on(std::string event, std::function<void(const engine::Event&)> handler);

		// Calls handler in update() with the result of every command of that name sent through the binding, after
		// the sender's done, while the subscription exists: e.g. to show what a command run from a menu did.
		[[nodiscard]] Subscription onResult(std::string command, std::function<void(const engine::Result&)> handler);

		// Calls apply in update() with what read returns, the first time and whenever it changed since: for values
		// that change faster than the UI draws, such as the playback position and meters, which the UI reads once a
		// frame instead of getting an event for every change. shows is the element that shows the value: after apply,
		// the window it is in draws in that step, and no other window does for it. An apply that returns bool tells
		// whether it changed what an element shows, and the window draws only then: e.g. a time display whose text
		// changes less often than the position it shows. With null nothing draws for it, so apply must ask for a draw
		// itself if it changes an element (Rml::Context::RequestNextUpdate(0)).
		template <typename T, typename Apply>
		[[nodiscard]] Subscription watch(Rml::Element* shows, std::function<T()> read, Apply apply)
		{
			using Returns = std::invoke_result_t<Apply&, const T&>;
			static_assert(std::is_void_v<Returns> || std::is_same_v<Returns, bool>, "apply returns nothing or bool");
			return follow(
				[shows = shows != nullptr ? shows->GetObserverPtr() : Rml::ObserverPtr<Rml::Element>(),
					read = std::move(read), apply = std::move(apply), last = std::optional<T>()]() mutable
				{
					T value = read();
					if (last && *last == value)
						return;
					last = value;
					if constexpr (std::is_same_v<Returns, bool>)
					{
						if (apply(std::as_const(value)))
							redraw(shows.get());
					}
					else
					{
						apply(std::as_const(value));
						redraw(shows.get());
					}
				});
		}

		// Hands the results and events that arrived to their handlers, in order, then reads the watched values. The
		// shell calls it in every step (Shell::eachStep). Returns whether it watches values, so that the shell keeps
		// stepping once a frame while it does.
		bool update();

	private:
		friend class Subscription;

		struct Handler
		{
			std::string event;
			std::function<void(const engine::Event&)> call;
		};

		struct Waiting
		{
			std::string command;
			std::function<void(const engine::Result&)> done;
			bool quiet;   // done draws what it changed itself (sendQuietly)
			bool awaited; // settle waits for it (sendAwaited)
		};

		// A step of sendStep, until it is sent.
		struct Step
		{
			std::string merge;
			std::string description;
			engine::Json commands;
			std::function<void(const engine::Result&)> done;
		};

		// The steps of one thing: the dones of those in flight, in order, those that wait, and when the engine last
		// took one. A record with nothing in flight or waiting goes away in the update() after a project read answered
		// after taken, once no other is out.
		struct Steps
		{
			std::deque<std::function<void(const engine::Result&)>> inFlight;
			std::deque<Step> waiting;
			// The newest step in flight and m_handed when its first event was handed on, 0 before.
			engine::RequestId request = 0;
			uint64_t announced = 0;
			uint64_t taken =
				0; // when the engine took the last step: announced, or m_handed at its result without events
			engine::Json shown; // sendStep's, merged
		};

		// The controls of a gesture that goes on, by what its steps change: what lets them go.
		struct Touched
		{
			std::string what;
			std::string merge;
			std::string description;
			engine::Json release; // the automation.release command, or null if automation can write none of them
		};

		void takeAutomation(const engine::Json& values);
		// Gives a channel.set or parameter.set, or each one of a transaction, the values that automation plays for the
		// parameters it changes as from; returns whether any plays.
		bool countFromPlaying(const std::string& command, engine::Json& parameters) const;
		Subscription follow(std::function<void()> read);
		void end(uint64_t id) noexcept;
		// Each returns whether handlers took the message.
		bool take(const engine::Message& message);
		bool answer(const engine::Result& result);
		bool dispatch(const engine::Event& event);
		// Draws the element's window in the shell's step (Rml::Context::RequestNextUpdate).
		static void redraw(Rml::Element* shows);
		void sendWaitingSteps(const std::string& before, const std::string* except = nullptr);
		engine::RequestId transmit(std::string command, engine::Json parameters,
			std::function<void(const engine::Result&)> done, bool quiet, bool awaited = false);
		void sendNextStep(const std::string& what);
		void answerStep(const std::string& what, const engine::Result& result);
		// Hands on results and events until done returns true, for at most timeout; returns done().
		bool handOnUntil(std::chrono::milliseconds timeout, const std::function<bool()>& done);
		// Runs what afterAwaited holds while no awaited query is out (all of it with force); returns whether any ran.
		bool runHeld(bool force);

		std::atomic<bool> m_woken{false}; // woken was called and update() hasn't run since
		engine::Client m_client;
		ProjectReads m_projectReads{*this};
		std::function<void()> m_handled;
		std::map<engine::RequestId, Waiting> m_waiting; // commands sent, until their results arrive
		std::map<uint64_t, Handler> m_handlers;
		std::map<uint64_t, Waiting> m_resultHandlers; // onResult's, by subscription
		std::map<uint64_t, std::function<void()>> m_watches;
		std::map<std::string, Steps> m_steps; // sendStep's, by what they change; update() erases drained entries
		std::map<int, std::vector<Touched>> m_touched;     // by gesture
		std::map<uint64_t, engine::Json> m_automated;      // automation.values' items, by channel or bus
		std::map<uint64_t, std::set<std::string>> m_moved; // moved()'s
		std::set<std::string> m_queries;                   // the engine's commands that only read
		size_t m_awaited = 0;                              // queries sent with sendAwaited and not answered yet
		std::deque<std::function<void()>> m_held;          // afterAwaited's, in order
		bool m_runningHeld = false;                        // runHeld runs one
		uint64_t m_handed = 0;
		uint64_t m_changesSent = 0;
		uint64_t m_projectRead = 0; // m_handed when the last successful project.get's answer was handed on
		uint64_t m_owners = 0;      // stepOwner's
		uint64_t m_nextId = 1;
	};
}
