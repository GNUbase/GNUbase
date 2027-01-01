// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/enginebinding.h"

#include "platform/log.h"

#include <RmlUi/Core/Context.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace gnubase::ui
{
	using engine::Json;

	bool changedOnly(const engine::Event& historyChanged, std::initializer_list<std::string_view> names)
	{
		const auto events = historyChanged.data.find("events");
		if (events == historyChanged.data.end() || !events->is_array() || events->empty())
			return false;
		return std::all_of(events->begin(), events->end(),
			[names](const engine::Json& event)
			{
				return event.is_string() &&
					std::find(names.begin(), names.end(), event.get_ref<const std::string&>()) != names.end();
			});
	}

	bool lockedByFreeze(const engine::Json& project, uint64_t track)
	{
		if (!project.is_object())
			return false;
		const auto find = [&project](const char* list, uint64_t id) -> const engine::Json*
		{
			const auto found = project.find(list);
			if (found == project.end() || !found->is_array())
				return nullptr;
			for (const engine::Json& item : *found)
				if (item.is_object() && item.value("id", uint64_t{0}) == id)
					return &item;
			return nullptr;
		};
		const engine::Json* found = find("tracks", track);
		if (found == nullptr)
			return false;
		if (!found->value("frozen", engine::Json()).is_null())
			return true;
		if (found->value("type", std::string()) != "midi")
			return false;
		const engine::Json* channel = find("channels", found->value("channel", uint64_t{0}));
		if (channel == nullptr)
			return false;
		const engine::Json* output = find("channels", channel->value("output", uint64_t{0}));
		if (output == nullptr)
			return false;
		const engine::Json* outputTrack = find("tracks", output->value("track", uint64_t{0}));
		return outputTrack != nullptr && !outputTrack->value("frozen", engine::Json()).is_null();
	}

	engine::Json* takeChannel(engine::Json& project, const engine::Event& channelChanged, engine::Json* before)
	{
		const auto channel = channelChanged.data.find("channel");
		const auto channels = project.find("channels");
		if (channel == channelChanged.data.end() || !channel->is_object() || channels == project.end() ||
			!channels->is_array())
			return nullptr;
		const engine::Json id = channel->value("id", engine::Json());
		for (engine::Json& each : *channels)
			if (each.is_object() && each.value("id", engine::Json()) == id)
			{
				if (before != nullptr)
					*before = std::move(each);
				each = *channel; // in place, so pointers to it stay valid
				return &each;
			}
		return nullptr;
	}

	engine::Json* takeBus(engine::Json& project, const engine::Event& busChanged)
	{
		const auto bus = busChanged.data.find("bus");
		const auto busses = project.find("busses");
		if (bus == busChanged.data.end() || !bus->is_object() || busses == project.end() || !busses->is_array())
			return nullptr;
		const engine::Json id = bus->value("id", engine::Json());
		for (engine::Json& each : *busses)
			if (each.is_object() && each.value("id", engine::Json()) == id)
			{
				each = *bus; // in place, so pointers into the project stay valid
				return &each;
			}
		return nullptr;
	}

	std::vector<engine::Event> ChannelSteps::settle(
		const engine::Event& changed, std::initializer_list<std::string_view> names)
	{
		std::vector<engine::Event> kept = std::exchange(m_kept, {});
		if (!changedOnly(changed, names))
			kept.clear();
		return kept;
	}

	bool levelsOnly(const engine::Json& before, const engine::Json& after)
	{
		if (!before.is_object() || !after.is_object() || before.size() != after.size())
			return false;
		for (auto value = after.begin(); value != after.end(); ++value)
		{
			const std::string& key = value.key();
			const bool level = key == "volume" || key == "pan" || key == "panLeft" || key == "panRight" ||
				key == "surround" || key == "midiVolume" || key == "midiPan" || key == "sends" || key == "cueSends";
			if (!level && before.value(key, engine::Json()) != value.value())
				return false;
		}
		return true;
	}

	void LevelSteps::read(const engine::Json& project)
	{
		const auto channels = project.find("channels");
		if (channels == project.end() || !channels->is_array())
			return;
		for (const engine::Json& channel : *channels)
			if (channel.is_object())
				m_channels[channel.value("id", uint64_t{0})] = channel;
	}

	bool LevelSteps::levelsOnly(const engine::Event& changed)
	{
		const std::vector<engine::Event> kept = std::exchange(m_kept, {});
		if (changed.name == "project.reset")
		{
			m_channels.clear(); // the next project's channels may have the same ids
			return false;
		}
		// A step that changed only busses' volumes changes no channel either, so it needs no view (#1881).
		bool levels = changedOnly(changed, {"channel.changed", "bus.volume.changed", "bus.sections.changed"});
		// Every kept channel is the channel as it is now, also after a step that changed more: a later step that
		// changes it back isn't levels only.
		for (const engine::Event& event : kept)
		{
			const auto channel = event.data.find("channel");
			if (channel == event.data.end() || !channel->is_object())
				continue;
			engine::Json& before = m_channels[channel->value("id", uint64_t{0})];
			if (!ui::levelsOnly(before, *channel))
				levels = false;
			before = *channel;
		}
		return levels;
	}

	engine::Json quickControlStep(const engine::Json& slot, const engine::Json& value)
	{
		if (!slot.contains("channel"))
			return Json::array();
		Json target = slot.at("target");
		target.erase("track"); // another track's parameter is named by its channel
		return Json::array({{{"command", "parameter.set"},
			{"parameters",
				{{"channel", slot.at("channel")}, {"target", std::move(target)},
					{value.is_string() ? "text" : "value", value}}}}});
	}

	void ProjectReads::read(std::function<void(const engine::Result&)> done)
	{
		if (m_loading && (m_binding.handed() != m_sentAt || m_binding.changesSent() != m_changesBefore))
		{
			m_next.push_back(std::move(done));
			return;
		}
		m_current.push_back(std::move(done));
		if (!m_loading)
			send();
	}

	void ProjectReads::send()
	{
		m_loading = true;
		m_sentAt = m_binding.handed();
		m_changesBefore = m_binding.changesSent();
		m_binding.send("project.get", engine::Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired())
					return;
				m_loading = false;
				const std::vector<std::function<void(const engine::Result&)>> done = std::exchange(m_current, {});
				// Before the answer goes on, so that an editor that asks again in it joins the next read.
				if (!m_next.empty())
				{
					m_current = std::exchange(m_next, {});
					send();
				}
				for (const std::function<void(const engine::Result&)>& each : done)
					each(result);
			});
	}

	Subscription::Subscription(Subscription&& other) noexcept
		: m_binding(std::exchange(other.m_binding, nullptr)), m_id(other.m_id)
	{
	}

	Subscription& Subscription::operator=(Subscription&& other) noexcept
	{
		if (this != &other)
		{
			end();
			m_binding = std::exchange(other.m_binding, nullptr);
			m_id = other.m_id;
		}
		return *this;
	}

	Subscription::~Subscription()
	{
		end();
	}

	void Subscription::end() noexcept
	{
		if (m_binding != nullptr)
			m_binding->end(m_id);
		m_binding = nullptr;
	}

	namespace
	{
		// Every binding there is, for gestureEnded. Only on the UI thread.
		std::vector<EngineBinding*>& bindings()
		{
			static std::vector<EngineBinding*> all;
			return all;
		}

		// The parameters of a command if it changes what automation can write, else null.
		Json* writtenBy(const std::string& command, Json& parameters)
		{
			const auto names = [&parameters](std::initializer_list<const char*> keys)
			{
				return std::any_of(
					keys.begin(), keys.end(), [&parameters](const char* key) { return parameters.contains(key); });
			};
			const bool written = command == "parameter.set" ||
				(command == "bus.set" && names({"pre", "eq", "strip"})) ||
				(command == "channel.set" &&
					names({"volume", "pan", "panLeft", "panRight", "mute", "sends", "pre", "eq", "strip", "surround"}));
			return written ? &parameters : nullptr;
		}

		// Lets go of the controls that a command, or each command of a transaction, changes.
		void letGo(const std::string& command, Json& parameters)
		{
			if (command == "history.transaction")
				for (Json& each : parameters.at("commands"))
					letGo(each.at("command").get<std::string>(), each["parameters"]);
			else if (Json* written = writtenBy(command, parameters))
				(*written)["released"] = true;
		}

		// The values of a channel's key that a change of it names, as the change has them: bands and sends go by
		// their numbers.
		Json named(const Json& values, const Json& change)
		{
			if (change.is_object())
			{
				Json picked = Json::object();
				for (const auto& [key, value] : change.items())
					if (values.contains(key))
						picked[key] = named(values.at(key), value);
				return picked;
			}
			if (!change.is_array())
				return values;
			Json picked = Json::array();
			for (const Json& item : change)
			{
				const char* const number = item.contains("band") ? "band" : "send";
				picked.push_back(named(values.at(item.at(number).get<size_t>() - 1), item));
				picked.back()[number] = item.at(number);
			}
			return picked;
		}
	}

	EngineBinding::EngineBinding(engine::Engine& engine, std::function<void()> woken, std::function<void()> handled)
		: m_client(engine, "ui",
			  [this, woken = std::move(woken)]
			  {
				  if (woken && !m_woken.exchange(true))
					  woken();
			  }),
		  m_handled(std::move(handled))
	{
		for (const engine::CommandInfo& info : engine.commands())
			if (info.query)
				m_queries.insert(info.name);
		bindings().push_back(this);
	}

	EngineBinding::~EngineBinding()
	{
		bindings().erase(std::remove(bindings().begin(), bindings().end(), this), bindings().end());
	}

	engine::RequestId EngineBinding::send(
		std::string command, engine::Json parameters, std::function<void(const engine::Result&)> done)
	{
		sendWaitingSteps(command);
		letGo(command, parameters);
		countFromPlaying(command, parameters);
		return transmit(std::move(command), std::move(parameters), std::move(done), false);
	}

	engine::RequestId EngineBinding::sendState(
		std::string command, engine::Json parameters, std::function<void(const engine::Result&)> done)
	{
		const uint64_t changes = m_changesSent;
		const engine::RequestId id = transmit(std::move(command), std::move(parameters), std::move(done), false);
		m_changesSent = changes; // it isn't the project's
		return id;
	}

	void EngineBinding::sendQuietly(
		std::string command, engine::Json parameters, std::function<void(const engine::Result&)> done)
	{
		sendWaitingSteps(command);
		transmit(std::move(command), std::move(parameters), std::move(done), true);
	}

	engine::RequestId EngineBinding::sendAwaited(
		std::string command, engine::Json parameters, std::function<void(const engine::Result&)> done)
	{
		sendWaitingSteps(command);
		return transmit(std::move(command), std::move(parameters), std::move(done), false, true);
	}

	void EngineBinding::afterAwaited(std::function<void()> run)
	{
		if (m_awaited == 0 && (m_held.empty() || m_runningHeld))
			run();
		else
			m_held.push_back(std::move(run));
	}

	void EngineBinding::releaseHeld()
	{
		runHeld(true);
	}

	bool EngineBinding::runHeld(bool force)
	{
		bool ran = false;
		while (!m_held.empty() && (force || m_awaited == 0))
		{
			const std::function<void()> run = std::move(m_held.front());
			m_held.pop_front();
			const bool running = std::exchange(m_runningHeld, true);
			run();
			m_runningHeld = running;
			ran = true;
		}
		return ran;
	}

	void EngineBinding::sendWaitingSteps(const std::string& before, const std::string* except)
	{
		// A command that may change something goes after the steps the user made before it, e.g. an undo right after a
		// drag undoes all of the drag.
		if (m_queries.count(before) == 0)
			for (auto& [what, steps] : m_steps)
				if (except == nullptr || what != *except)
					while (!steps.waiting.empty())
						sendNextStep(what);
	}

	engine::RequestId EngineBinding::transmit(std::string command, engine::Json parameters,
		std::function<void(const engine::Result&)> done, bool quiet, bool awaited)
	{
		if (m_queries.count(command) == 0)
			++m_changesSent;
		std::string name = command;
		const engine::RequestId id = m_client.send(std::move(command), std::move(parameters));
		m_waiting.emplace(id, Waiting{std::move(name), std::move(done), quiet, awaited});
		if (awaited)
			++m_awaited;
		return id;
	}

	void EngineBinding::sendStep(int gesture, const std::string& what, std::string description, engine::Json commands,
		std::function<void(const engine::Result&)> done, const engine::Json& shown, const std::string& merge)
	{
		Step step{gesture != 0 ? (merge.empty() ? what : merge) + " " + std::to_string(gesture) : std::string(),
			std::move(description), std::move(commands), std::move(done)};
		Steps& steps = m_steps[what];
		const auto gestures = m_touched.find(gesture);
		// While steps are out, the control shows the last one's value, which is the static value then.
		const bool first = steps.inFlight.empty() && steps.waiting.empty() &&
			(gestures == m_touched.end() ||
				std::none_of(gestures->second.begin(), gestures->second.end(),
					[&what](const Touched& each) { return each.what == what; }));
		Json controls = Json::array();
		bool counted = false;
		for (Json& each : step.commands)
		{
			const std::string command = each.at("command").get<std::string>();
			if (gesture == 0)
				letGo(command, each["parameters"]);
			else if (const Json* written = writtenBy(command, each["parameters"]))
				controls.push_back(*written);
			if (first)
				counted = countFromPlaying(command, each["parameters"]) || counted;
		}
		if (gesture != 0 && (!controls.empty() || counted))
		{
			std::vector<Touched>& touched = m_touched[gesture];
			touched.erase(std::remove_if(touched.begin(), touched.end(),
							  [&what](const Touched& each) { return each.what == what; }),
				touched.end());
			Json release;
			if (!controls.empty())
				release = {{"command", "automation.release"}, {"parameters", {{"controls", std::move(controls)}}}};
			touched.push_back({what, step.merge, step.description, std::move(release)});
		}
		// Other keys' older steps go first, even when returning to a control with an earlier step still in flight.
		// Leave this key's own queue alone so an ongoing gesture keeps coalescing its waiting value.
		sendWaitingSteps({}, &what);
		// While no step of the record is out and a project read after its last taken one is in, the project has what
		// it kept, and a change from elsewhere since, such as an undo, may have changed that: the record keeps only
		// the new step's then, not an older value of another event until the record goes (#1550).
		if (steps.inFlight.empty() && steps.waiting.empty() && steps.taken < m_projectRead)
			steps.shown = nullptr;
		if (!shown.is_null())
			steps.shown.merge_patch(shown);
		if (!step.merge.empty() && !steps.waiting.empty() && steps.waiting.back().merge == step.merge)
			steps.waiting.back() = std::move(step); // the newer value of the same gesture
		else
			steps.waiting.push_back(std::move(step));
		if (steps.inFlight.empty())
			sendNextStep(what);
	}

	void EngineBinding::endGesture(int gesture)
	{
		const auto ended = m_touched.find(gesture);
		if (ended == m_touched.end())
			return;
		const std::vector<Touched> touched = std::move(ended->second);
		m_touched.erase(ended);
		for (const Touched& each : touched)
		{
			if (each.release.is_null())
				continue;
			// With the gesture's last value if that still waits, else as a command after it, which the engine runs
			// after the step in flight. It changes no value, so what the control shows and the record of its steps
			// don't wait for it: an answer to it says nothing of the value then.
			if (const auto steps = m_steps.find(each.what); steps != m_steps.end() && !steps->second.waiting.empty() &&
				steps->second.waiting.back().merge == each.merge)
				steps->second.waiting.back().commands.push_back(each.release);
			else
				transmit("history.transaction",
					{{"description", each.description}, {"merge", each.merge},
						{"commands", Json::array({each.release})}},
					{}, false);
		}
	}

	void EngineBinding::gestureEnded(int gesture)
	{
		for (EngineBinding* binding : bindings())
			binding->endGesture(gesture);
	}

	bool EngineBinding::countFromPlaying(const std::string& command, Json& parameters) const
	{
		if (command == "history.transaction")
		{
			bool any = false;
			for (Json& each : parameters.at("commands"))
				any = countFromPlaying(each.at("command").get<std::string>(), each["parameters"]) || any;
			return any;
		}
		if ((command != "channel.set" && command != "parameter.set") || !parameters.contains("channel"))
			return false;
		const auto found = m_automated.find(parameters.at("channel").get<uint64_t>());
		if (found == m_automated.end())
			return false;
		if (command == "parameter.set")
		{
			const std::optional<double> value = playing(found->first, parameters.at("target"));
			if (value)
				parameters["from"] = *value;
			return value.has_value();
		}
		const Json& shown = found->second.at("shown");
		Json from = Json::object();
		for (const char* key :
			{"volume", "pan", "panLeft", "panRight", "midiPan", "sends", "pre", "eq", "strip", "surround"})
			if (parameters.contains(key) && shown.contains(key))
				from[key] = named(shown.at(key), parameters.at(key));
		if (from.empty())
			return false;
		parameters["from"] = std::move(from);
		return true;
	}

	const Json& EngineBinding::playing(const Json& channel, const std::string& key) const
	{
		const auto found = m_automated.find(channel.value("id", uint64_t{0}));
		return found != m_automated.end() && found->second.at("shown").contains(key) ? found->second.at("shown")
																					 : channel;
	}

	std::optional<double> EngineBinding::playing(uint64_t channel, const Json& target) const
	{
		if (const auto found = m_automated.find(channel); found != m_automated.end())
			for (const Json& each : found->second.at("values"))
				if (each.at("target") == target)
					return each.at("value").get<double>();
		return std::nullopt;
	}

	Json EngineBinding::playingSlot(Json slot) const
	{
		if (!slot.contains("channel"))
			return slot;
		Json target = slot.at("target");
		target.erase("track");
		const std::optional<double> value = playing(slot.at("channel").get<uint64_t>(), target);
		if (!value)
			return slot;
		slot["value"] = *value;
		if (const Json& options = slot.at("options"); !options.empty())
		{
			const double index = std::round(*value - slot.at("minimum").get<double>());
			slot["text"] =
				options.at(static_cast<size_t>(std::clamp(index, 0.0, static_cast<double>(options.size() - 1))));
		}
		return slot;
	}

	bool EngineBinding::movedSlots(const Json& slots) const
	{
		return std::any_of(slots.begin(), slots.end(), [this](const Json& slot)
			{ return slot.contains("channel") && !moved(slot.at("channel").get<uint64_t>()).empty(); });
	}

	const std::set<std::string>& EngineBinding::moved(uint64_t channel) const
	{
		static const std::set<std::string> none;
		const auto found = m_moved.find(channel);
		return found != m_moved.end() ? found->second : none;
	}

	void EngineBinding::takeAutomation(const Json& values)
	{
		std::map<uint64_t, Json> automated;
		for (const Json& item : values.at("channels"))
			automated[item.at(item.contains("bus") ? "bus" : "channel").get<uint64_t>()] = item;
		m_moved.clear();
		// What differs from the other one: the keys of both, as a lane that stops playing takes its key away.
		const auto compare = [this](const auto& items, const auto& others)
		{
			for (const auto& [id, item] : items)
			{
				const auto other = others.find(id);
				if (other == others.end() || item.at("values") != other->second.at("values"))
					m_moved[id].insert("values");
				for (const auto& [key, value] : item.at("shown").items())
					if (other == others.end() || other->second.at("shown").value(key, Json()) != value)
						m_moved[id].insert(key);
			}
		};
		compare(automated, m_automated);
		compare(m_automated, automated);
		m_automated = std::move(automated);
	}

	void EngineBinding::sendNextStep(const std::string& what)
	{
		const auto entry = m_steps.find(what);
		Steps& steps = entry->second;
		Step step = std::move(steps.waiting.front());
		steps.waiting.pop_front();
		steps.inFlight.push_back(std::move(step.done));
		steps.announced = 0;
		// An entry goes only in update() and only once no step of it waits for its answer, so the key outlives it.
		const std::string* key = &entry->first;
		steps.request = transmit(
			"history.transaction",
			{{"description", std::move(step.description)}, {"merge", std::move(step.merge)},
				{"commands", std::move(step.commands)}},
			[this, key](const engine::Result& result) { answerStep(*key, result); }, false);
	}

	void EngineBinding::answerStep(const std::string& what, const engine::Result& result)
	{
		std::function<void(const engine::Result&)> done;
		if (const auto steps = m_steps.find(what); steps != m_steps.end() && !steps->second.inFlight.empty())
		{
			done = std::move(steps->second.inFlight.front()); // results come in the order the steps went
			steps->second.inFlight.pop_front();
			if (result.ok())
				steps->second.taken = steps->second.announced != 0 ? steps->second.announced : m_handed;
			if (steps->second.request == result.request)
			{
				steps->second.request = 0;
				steps->second.announced = 0;
			}
		}
		if (done)
			done(result);
		else if (!result.ok())
			logging::warning("history.transaction from the UI failed: {}", result.error);
		// done may have sent the next step itself.
		if (const auto steps = m_steps.find(what);
			steps != m_steps.end() && steps->second.inFlight.empty() && !steps->second.waiting.empty())
			sendNextStep(what);
	}

	bool EngineBinding::sending(const std::string& what) const
	{
		const auto steps = m_steps.find(what);
		return steps != m_steps.end() && (!steps->second.inFlight.empty() || !steps->second.waiting.empty());
	}

	bool EngineBinding::ahead(const std::string& what, uint64_t read) const
	{
		const auto steps = m_steps.find(what);
		return sending(what) || (steps != m_steps.end() && steps->second.taken > read);
	}

	const engine::Json* EngineBinding::shown(const std::string& what, uint64_t read) const
	{
		const auto steps = m_steps.find(what);
		if (steps == m_steps.end() || steps->second.shown.is_null() || !ahead(what, read))
			return nullptr;
		return &steps->second.shown;
	}

	size_t EngineBinding::waiting(const std::string& command) const
	{
		return static_cast<size_t>(std::count_if(m_waiting.begin(), m_waiting.end(),
			[&command](const auto& waiting) { return waiting.second.command == command; }));
	}

	Subscription EngineBinding::on(std::string event, std::function<void(const engine::Event&)> handler)
	{
		const uint64_t id = m_nextId++;
		m_handlers.emplace(id, Handler{std::move(event), std::move(handler)});
		return {*this, id};
	}

	Subscription EngineBinding::onResult(std::string command, std::function<void(const engine::Result&)> handler)
	{
		const uint64_t id = m_nextId++;
		m_resultHandlers.emplace(id, Waiting{std::move(command), std::move(handler), false, false});
		return {*this, id};
	}

	Subscription EngineBinding::follow(std::function<void()> read)
	{
		const uint64_t id = m_nextId++;
		m_watches.emplace(id, std::move(read));
		return {*this, id};
	}

	void EngineBinding::end(uint64_t id) noexcept
	{
		m_handlers.erase(id);
		m_resultHandlers.erase(id);
		m_watches.erase(id);
	}

	bool EngineBinding::update()
	{
		// The records of controls whose steps have all been answered go away, so a session leaves no entry per channel
		// and parameter a gesture touched (#746). Only once a project read answered after the last step that the
		// engine took was handed on and no other is out, since until then a view may have no read newer than the
		// control and show an older one again, e.g. the inspector after a track change (#1305). One update late, so
		// that the views showing what the last update handed on still ask sending() and ahead() about them; a step in
		// flight keeps its record, so the keys the answers carry outlive them (sendNextStep).
		const bool reading = waiting("project.get") != 0;
		for (auto entry = m_steps.begin(); entry != m_steps.end();)
			entry = entry->second.inFlight.empty() && entry->second.waiting.empty() && !reading &&
					entry->second.taken < m_projectRead
				? m_steps.erase(entry)
				: std::next(entry);
		m_woken = false; // before taking the messages, so one that arrives meanwhile wakes the UI again
		bool handled = false;
		while (std::optional<engine::Message> message = m_client.poll())
			handled = take(*message) || handled;
		if (handled && m_handled)
			m_handled();
		// Each function is taken out while it runs, since it may end its own subscription or others.
		std::vector<uint64_t> ids;
		ids.reserve(m_watches.size());
		for (const auto& [id, read] : m_watches)
			ids.push_back(id);
		for (const uint64_t id : ids)
		{
			auto found = m_watches.find(id);
			if (found == m_watches.end())
				continue;
			std::function<void()> read = std::move(found->second);
			read();
			if (found = m_watches.find(id); found != m_watches.end())
				found->second = std::move(read);
		}
		return !m_watches.empty();
	}

	bool EngineBinding::settle(std::chrono::milliseconds timeout)
	{
		return handOnUntil(timeout,
			[this]
			{
				// Only sooner: answerStep sends a waiting step once the one in flight is answered, which settle waits
				// for.
				sendWaitingSteps({});
				return std::all_of(m_waiting.begin(), m_waiting.end(), [this](const auto& waiting)
					{ return !waiting.second.awaited && m_queries.count(waiting.second.command) != 0; });
			});
	}

	bool EngineBinding::awaitHeld(std::chrono::milliseconds timeout)
	{
		return handOnUntil(timeout, [this] { return m_held.empty(); });
	}

	bool EngineBinding::handOnUntil(std::chrono::milliseconds timeout, const std::function<bool()>& done)
	{
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		for (;;)
		{
			update();
			if (done())
				return true;
			const auto left =
				std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
			if (left.count() <= 0)
				return false;
			if (const std::optional<engine::Message> message = m_client.wait(left);
				message && take(*message) && m_handled)
				m_handled();
		}
	}

	bool EngineBinding::take(const engine::Message& message)
	{
		if (const auto* result = std::get_if<engine::Result>(&message))
			return answer(*result);
		return dispatch(std::get<engine::Event>(message));
	}

	bool EngineBinding::answer(const engine::Result& result)
	{
		++m_handed;
		const auto found = m_waiting.find(result.request);
		if (found == m_waiting.end())
			return false;
		const Waiting waiting = std::move(found->second);
		m_waiting.erase(found);
		if (waiting.awaited)
			--m_awaited;
		if (waiting.command == "project.get" && result.ok()) // a failed one leaves the views with their older read
			m_projectRead = m_handed;
		if (waiting.command == "automation.values" && result.ok()) // the state that the event of that name follows
			dispatch({"automation.values", result.value});
		if (waiting.done)
			waiting.done(result);
		else if (!result.ok())
			logging::warning("{} from the UI failed: {}", waiting.command, result.error);
		// As in dispatch, each handler is taken out while it runs.
		std::vector<uint64_t> ids;
		for (const auto& [id, handler] : m_resultHandlers)
			if (handler.command == waiting.command)
				ids.push_back(id);
		const bool handled = (waiting.done && !waiting.quiet) || !ids.empty();
		for (const uint64_t id : ids)
		{
			auto handler = m_resultHandlers.find(id);
			if (handler == m_resultHandlers.end())
				continue;
			std::function<void(const engine::Result&)> call = std::move(handler->second.done);
			call(result);
			if (handler = m_resultHandlers.find(id); handler != m_resultHandlers.end())
				handler->second.done = std::move(call);
		}
		// What the user did meanwhile, once the last awaited answer is in and its done has run.
		const bool ranHeld = waiting.awaited && runHeld(false);
		return handled || ranHeld;
	}

	bool EngineBinding::dispatch(const engine::Event& event)
	{
		++m_handed;
		if (event.name == "automation.values") // before the views, which show it
			takeAutomation(event.data);
		// A step's events come before its answer and show what it changed: for a view that follows them, the engine
		// took the step with the first one (ahead).
		if (event.request != 0)
			for (auto& entry : m_steps)
				if (entry.second.request == event.request && entry.second.announced == 0)
					entry.second.announced = m_handed;
		std::vector<uint64_t> ids;
		for (const auto& [id, handler] : m_handlers)
			if (handler.event == event.name)
				ids.push_back(id);
		for (const uint64_t id : ids)
		{
			auto found = m_handlers.find(id);
			if (found == m_handlers.end())
				continue;
			std::function<void(const engine::Event&)> call = std::move(found->second.call);
			call(event);
			if (found = m_handlers.find(id); found != m_handlers.end())
				found->second.call = std::move(call);
		}
		return !ids.empty();
	}

	void EngineBinding::redraw(Rml::Element* shows)
	{
		if (shows == nullptr)
			return;
		if (Rml::Context* context = shows->GetContext())
			context->RequestNextUpdate(0);
	}
	// The channel that an output or a send to an object reaches (engine::routedObject): a slot's own channel, or
	// the object itself.
	Json routedObject(const Json& project, const Json& destination)
	{
		if (const auto slots = project.find("slots"); slots != project.end())
			for (const Json& slot : *slots)
				if (slot.at("id") == destination)
					return slot.at("channel");
		return destination;
	}

	// The format of the channel's output destination (an output bus or a group or effect channel), or none.
	std::optional<engine::ChannelFormat> destinationFormatOf(const Json& project, const Json& channel)
	{
		const Json output = routedObject(project, channel.value("output", Json(0)));
		// Without a copy of the lists: every strip asks for each of its sends' panner controls.
		for (const char* list : {"busses", "channels", "cueMixes"})
			if (const auto found = project.find(list); found != project.end())
				for (const Json& each : *found)
					if (each.at("id") == output)
						return engine::formatFromName(each.at("format").get<std::string>());
		return std::nullopt;
	}

	// The panner a channel plays (engine::channelPannerFor): the one its routing gives it, or the format converter
	// where the channel's Channel Panner submenu chose it (reference manual pp. 831-833). None for mono into mono, a
	// channel wider than stereo, nor without a destination. A cue mix is a destination too, for its cue sends.
	engine::Panner pannerOf(const Json& project, const Json& channel)
	{
		const std::optional<engine::ChannelFormat> destination = destinationFormatOf(project, channel);
		const std::optional<engine::ChannelFormat> format =
			engine::formatFromName(channel.at("format").get<std::string>());
		if (!format || !destination)
			return engine::Panner::None;
		const engine::ChannelPanner choice =
			engine::channelPannerFromName(channel.value("channelPanner", std::string("panner")))
				.value_or(engine::ChannelPanner::Panner);
		return engine::channelPannerFor(*format, *destination, choice);
	}

	// Whether a channel's Channel Panner submenu offers a choice (engine::channelPannerChoosable): the converter
	// where it is the alternative to the panner the routing gives.
	bool channelPannerChoosable(const Json& project, const Json& channel)
	{
		const std::optional<engine::ChannelFormat> destination = destinationFormatOf(project, channel);
		const std::optional<engine::ChannelFormat> format =
			engine::formatFromName(channel.at("format").get<std::string>());
		return format && destination && engine::channelPannerChoosable(*format, *destination);
	}

}
