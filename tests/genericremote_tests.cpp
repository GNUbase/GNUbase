// SPDX-License-Identifier: GPL-3.0-or-later
// The generic remote (#194, reference manual pp. 1091-1095, docs/features/generic-remote.md): genericRemote.setup and
// genericRemote.set keep a table of controls and banks of assignments, genericRemote.learn takes a control's message
// from the input, and genericRemote.remoteInput lets the messages that come in change channel parameters and run
// engine commands.
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "platform/hosttime.h"
#include "platform/midi/dummyport.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using namespace gnubase::engine;
using Catch::Approx;
using Catch::Matchers::ContainsSubstring;

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	std::string reject(Client& client, const std::string& command, Json parameters)
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	struct TestTrack
	{
		ObjectId track = 0;
		ObjectId channel = 0;
		size_t position = 0; // among the mixer's channels, which is what an assignment names
	};

	TestTrack addTrack(Client& client)
	{
		const Json added = run(client, "track.add", {{"type", "audio"}});
		// A new track comes last, and every track here has a channel.
		return {added.at("track").at("id").get<ObjectId>(), added.at("channel").at("id").get<ObjectId>(),
			run(client, "project.get").at("tracks").size() - 1};
	}

	Json control(const std::string& status, int address, bool receive = true, bool relative = false,
		bool pickup = false, int maxValue = 127)
	{
		return {{"name", status + std::to_string(address)}, {"status", status}, {"channel", 0}, {"address", address},
			{"maxValue", maxValue}, {"receive", receive}, {"transmit", false}, {"relative", relative},
			{"pickup", pickup}};
	}

	Json parameterAssignment(const Json& channel, const std::string& type, bool pushButton = false, bool toggle = false)
	{
		return {{"target", {{"type", "parameter"}, {"channel", channel}, {"target", {{"type", type}}}}},
			{"pushButton", pushButton}, {"toggle", toggle}, {"notAutomated", false}};
	}

	// The volume of the bus at a position among the top-level busses of a direction.
	Json busAssignment(const std::string& direction, int position)
	{
		Json assignment = parameterAssignment(position, "volume");
		assignment["target"]["bus"] = direction;
		return assignment;
	}

	Json transmitting(Json control)
	{
		control["transmit"] = true;
		return control;
	}

	using Bytes = std::vector<int>;

	// An engine with the dummy MIDI ports Keys and Lights, and what it sent to Lights.
	struct Device
	{
		Device()
		{
			auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
			backend = dummy.get();
			backend->addLoopback("Keys");
			backend->addLoopback("Lights");
			std::vector<std::unique_ptr<gnubase::midi::Backend>> midi;
			midi.push_back(std::move(dummy));
			engine = std::make_unique<Engine>(gnubase::audio::makeBackends(), "", std::move(midi));
			client = std::make_unique<Client>(*engine);
			listen();
		}

		void listen()
		{
			input = backend->openInput("Lights",
				[this](const gnubase::audio::MidiMessage& message, gnubase::HostTime /*time*/)
				{ received.emplace_back(message.bytes.begin(), message.bytes.begin() + message.size); });
		}

		// The messages since the last call. The command that sent them has answered, so they are all there.
		std::vector<Bytes> sent() { return std::exchange(received, {}); }

		gnubase::midi::DummyBackend* backend = nullptr;
		std::vector<Bytes> received; // written on the command thread, read once it has answered
		std::unique_ptr<Engine> engine;
		std::unique_ptr<Client> client;
		std::unique_ptr<gnubase::midi::Input> input;
	};

	Json commandAssignment(const std::string& command, const Json& parameters)
	{
		return {{"target", {{"type", "command"}, {"command", command}, {"parameters", parameters}}},
			{"pushButton", true}, {"toggle", false}};
	}

	// A one-bank setup: the controls and the assignments of bank 0.
	void setup(Client& client, const Json& controls, const Json& assignments, const std::string& input = "")
	{
		run(client, "genericRemote.set",
			{{"input", input}, {"controls", controls},
				{"banks", Json::array({Json{{"name", "Bank 1"}, {"assignments", assignments}}})}, {"bank", 0}});
	}

	Json message(int status, int channel, int data1, int data2 = 0)
	{
		return {{"status", status}, {"channel", channel}, {"data1", data1}, {"data2", data2}};
	}

	Json parameterOf(Client& client, const TestTrack& track, const std::string& type)
	{
		return run(client, "parameter.get", {{"channel", track.channel}, {"target", {{"type", type}}}}).at("parameter");
	}

	double panOf(Client& client, const TestTrack& track)
	{
		return parameterOf(client, track, "pan").at("value").get<double>();
	}

	TestTrack addMidiTrack(Client& client)
	{
		const Json added = run(client, "track.add", {{"type", "midi"}});
		return {added.at("track").at("id").get<ObjectId>(), added.at("channel").at("id").get<ObjectId>(),
			run(client, "project.get").at("tracks").size() - 1};
	}

	// A MIDI channel's midiVolume or midiPan.
	Json midiOf(Client& client, const TestTrack& track, const std::string& key)
	{
		const Json project = run(client, "project.get");
		for (const Json& channel : project.at("channels"))
			if (channel.at("id") == track.channel)
				return channel.at(key);
		return nullptr;
	}

	// The top-level busses of a direction, which is what an assignment counts.
	std::vector<ObjectId> bussesOf(Client& client, const std::string& direction)
	{
		std::vector<ObjectId> found;
		const Json project = run(client, "project.get");
		for (const Json& bus : project.at("busses"))
			if (bus.at("direction") == direction && bus.at("parent") == 0)
				found.push_back(bus.at("id").get<ObjectId>());
		return found;
	}

	ObjectId addBus(Client& client, const Json& parameters)
	{
		return run(client, "bus.add", parameters).at("bus").at("id").get<ObjectId>();
	}

	double volumeOf(Client& client, ObjectId id)
	{
		const Json project = run(client, "project.get");
		for (const Json& bus : project.at("busses"))
			if (bus.at("id") == id)
				return bus.at("volume").get<double>();
		return 1000.0; // no such bus
	}

	void input(Client& client, const Json& events)
	{
		run(client, "genericRemote.remoteInput", {{"events", events}});
	}

	// The messages at a time of their own, in ms, so that what counts as one movement doesn't depend on the test's
	// speed.
	void inputAt(Client& client, double time, const Json& events)
	{
		run(client, "genericRemote.remoteInput", {{"time", time}, {"events", events}});
	}

	Json toggling(const char* setting)
	{
		return commandAssignment("transport.toggle", {{"setting", setting}});
	}

	// The notes from 1 on as buttons with a light, one for each assignment.
	void lights(Client& client, const Json& assignments)
	{
		Json controls = Json::array();
		for (size_t index = 0; index < assignments.size(); ++index)
			controls.push_back(transmitting(control("noteOn", static_cast<int>(index) + 1)));
		setup(client, controls, assignments);
		run(client, "genericRemote.set", {{"output", "dummy/out/Lights"}});
	}
}

TEST_CASE("genericRemote.set saves a setup globally and checks it", "[unit]")
{
	const gnubase::test::TempDir dir;
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		const TestTrack track = addTrack(client);

		// Defaults: no input, no controls, one empty bank, no learning and no focused track.
		const Json initial = run(client, "genericRemote.setup");
		CHECK(initial.at("input") == "");
		CHECK(initial.at("controls").empty());
		CHECK(initial.at("banks").size() == 1);
		CHECK(initial.at("bank") == 0);
		CHECK(initial.at("learn").is_null());
		CHECK(initial.at("track").is_null());

		// Controls without banks pad the banks' assignments with nulls.
		const Json controls = Json::array({control("cc", 7), control("noteOn", 36)});
		const Json saved = run(client, "genericRemote.set", {{"input", "dummy/in/Keys"}, {"controls", controls}});
		CHECK(saved.at("input") == "dummy/in/Keys");
		CHECK(saved.at("controls") == controls);
		CHECK(saved.at("banks")[0].at("assignments") == Json::array({nullptr, nullptr}));
		setup(client, controls, Json::array({parameterAssignment(track.position, "pan"), nullptr}), "dummy/in/Keys");

		// Refusals: assignments that don't fit the controls, a bank that isn't there, a command or parameter
		// assignment without what it acts on, a status that doesn't exist.
		CHECK_THAT(reject(client, "genericRemote.set",
					   {{"controls", Json::array()}, {"bank", 0},
						   {"banks", Json::array({Json{{"name", "x"}, {"assignments", Json::array({nullptr})}}})}}),
			ContainsSubstring("assignment"));
		CHECK_THAT(reject(client, "genericRemote.set", {{"bank", 1}}), ContainsSubstring("bank"));
		Json broken = parameterAssignment(nullptr, "pan");
		broken["target"].erase("target");
		CHECK_THAT(
			reject(client, "genericRemote.set",
				{{"banks", Json::array({Json{{"name", "x"}, {"assignments", Json::array({broken, nullptr})}}})}}),
			ContainsSubstring("target"));
		CHECK_THAT(reject(client, "genericRemote.set",
					   {{"banks",
						   Json::array({Json{{"name", "x"},
							   {"assignments",
								   Json::array({Json{{"target", {{"type", "command"}}}, {"pushButton", false},
													{"toggle", false}},
									   nullptr})}}})}}),
			ContainsSubstring("command"));
		Json odd = control("cc", 7);
		odd["status"] = "sysex";
		CHECK(!client.call("genericRemote.set", {{"controls", Json::array({odd})}}).ok());

		// Focus and learning are session state; an unknown track and control are refused.
		CHECK(run(client, "genericRemote.focus", {{"track", track.track}}).at("track") == track.track);
		CHECK_THAT(reject(client, "genericRemote.focus", {{"track", 9999}}), ContainsSubstring("9999"));
		CHECK(run(client, "genericRemote.learn", {{"control", 1}}).at("learn") == 1);
		CHECK_THAT(reject(client, "genericRemote.learn", {{"control", 2}}), ContainsSubstring("control"));
		CHECK(run(client, "genericRemote.learn").at("learn").is_null());
	}

	// A new engine with the same settings folder has the setup back, without the session state.
	Engine again(gnubase::audio::makeBackends(), dir.path());
	Client client(again);
	const Json restored = run(client, "genericRemote.setup");
	CHECK(restored.at("input") == "dummy/in/Keys");
	CHECK(restored.at("controls").size() == 2);
	CHECK(restored.at("banks")[0].at("assignments")[0].at("target").at("type") == "parameter");
	CHECK(restored.at("banks")[0].at("assignments")[1].is_null());
	CHECK(restored.at("track").is_null());
}

TEST_CASE("a control change moves a channel parameter over its range, in one undo step", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	const TestTrack track = addTrack(client);
	const TestTrack other = addTrack(client);
	setup(client, Json::array({control("cc", 7), control("cc", 8, false), control("cc", 9, true, false, false, 64)}),
		Json::array({parameterAssignment(track.position, "pan"), parameterAssignment(track.position, "pan"),
			parameterAssignment(nullptr, "pan")}),
		"dummy/in/Keys");

	input(client, Json::array({message(0xB0, 0, 7, 127)}));
	CHECK(panOf(client, track) == Approx(1.0));
	input(client, Json::array({message(0xB0, 0, 7, 0)}));
	CHECK(panOf(client, track) == Approx(-1.0));
	input(client, Json::array({message(0xB0, 0, 7, 64)}));
	CHECK(panOf(client, track) == Approx((64.0 / 127.0 * 2.0) - 1.0));

	// Other channels and controllers, and a control without receive, do nothing.
	input(client, Json::array({message(0xB0, 1, 7, 0), message(0xB0, 0, 6, 0), message(0xB0, 0, 8, 0)}));
	CHECK(panOf(client, track) == Approx((64.0 / 127.0 * 2.0) - 1.0));

	// Messages from another port are ignored, those of the input's port are taken.
	Json foreign = message(0xB0, 0, 7, 0);
	foreign["port"] = chordPadPortHash("dummy/in/Other");
	Json mine = message(0xB0, 0, 7, 127);
	mine["port"] = chordPadPortHash("dummy/in/Keys");
	input(client, Json::array({foreign}));
	CHECK(panOf(client, track) == Approx((64.0 / 127.0 * 2.0) - 1.0));
	input(client, Json::array({mine}));
	CHECK(panOf(client, track) == Approx(1.0));

	// The maximum value sets the control's top: 32 of 64 is the middle. The focused track takes an assignment without
	// a track, and none is focused at first.
	input(client, Json::array({message(0xB0, 0, 9, 32)}));
	CHECK(panOf(client, other) == Approx(0.0));
	run(client, "genericRemote.focus", {{"track", other.track}});
	input(client, Json::array({message(0xB0, 0, 9, 64)}));
	CHECK(panOf(client, other) == Approx(1.0));
	input(client, Json::array({message(0xB0, 0, 9, 16)}));
	CHECK(panOf(client, other) == Approx(-0.5));

	// A run of messages is one undo step.
	const size_t before = run(client, "history.get").at("position").get<size_t>();
	inputAt(client, 0.0, Json::array({message(0xB0, 0, 7, 0), message(0xB0, 0, 7, 127), message(0xB0, 0, 7, 0)}));
	CHECK(run(client, "history.get").at("position").get<size_t>() == before + 1);
	CHECK(panOf(client, track) == Approx(-1.0));
	run(client, "history.undo");
	CHECK(panOf(client, track) == Approx(1.0));

	// Nothing that changed leaves no undo step.
	const size_t steps = run(client, "history.get").at("position").get<size_t>();
	input(client, Json::array({message(0xB0, 0, 5, 0)}));
	CHECK(run(client, "history.get").at("position").get<size_t>() == steps);
}

TEST_CASE("one movement of the generic remote's controls is one undo step", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	const TestTrack track = addTrack(client);
	const TestTrack other = addTrack(client);
	setup(client, Json::array({control("cc", 7), control("cc", 8), control("noteOn", 36)}),
		Json::array({parameterAssignment(track.position, "pan"), parameterAssignment(other.position, "pan"),
			commandAssignment("track.add", {{"type", "audio"}})}));
	// The track quick controls listen to the same controller: their steps come between the generic remote's.
	run(client, "quickControl.assign", {{"track", track.track}, {"slot", 0}, {"target", {{"type", "volume"}}}});
	run(client, "quickControl.setRemote",
		{{"controls",
			Json::array({Json{{"channel", 0}, {"controller", 7}}, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
				nullptr})}});
	run(client, "quickControl.remoteFocus", {{"track", track.track}});
	const auto position = [&] { return run(client, "history.get").at("position").get<size_t>(); };
	const size_t before = position();
	const double volume = parameterOf(client, track, "volume").at("value").get<double>();

	for (int step = 0; step < 50; ++step)
	{
		const double time = 1000.0 + (step * 5.0);
		run(client, "quickControl.remoteInput",
			{{"time", time}, {"events", {{{"channel", 0}, {"controller", 7}, {"value", 70 + step}}}}});
		inputAt(client, time, Json::array({message(0xB0, 0, 7, 70 + step), message(0xB0, 0, 8, 60 - step)}));
	}
	CHECK(panOf(client, track) > 0.5);
	CHECK(panOf(client, other) < -0.5);
	CHECK(position() == before + 1);
	run(client, "history.undo");
	CHECK(panOf(client, track) == Approx(0.0));
	CHECK(panOf(client, other) == Approx(0.0));
	CHECK(parameterOf(client, track, "volume").at("value") == volume);

	// A pause starts a new step, and so does a command that a button runs in between.
	inputAt(client, 3000.0, Json::array({message(0xB0, 0, 7, 10)}));
	inputAt(client, 4000.0, Json::array({message(0xB0, 0, 7, 20)}));
	CHECK(position() == before + 2);
	inputAt(client, 4005.0, Json::array({message(0x90, 0, 36, 100)}));
	inputAt(client, 4010.0, Json::array({message(0xB0, 0, 7, 30)}));
	CHECK(position() == before + 4);
}

TEST_CASE("a control of the generic remote writes automation again after the cycle jumped", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}});
	const TestTrack track = addTrack(client);
	run(client, "automationLane.add", {{"track", track.track}, {"target", {{"type", "pan"}}}, {"write", true}});
	setup(client, Json::array({control("cc", 7)}), Json::array({parameterAssignment(track.position, "pan")}));
	const auto writing = [&] { return !run(client, "automation.get").at("writingLanes").empty(); };
	run(client, "transport.set", {{"left", 0}, {"right", 24000}, {"cycle", true}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 4800}});
	input(client, Json::array({message(0xB0, 0, 7, 127)}));
	CHECK(writing());
	run(client, "audio.render", {{"frames", 24000}});
	run(client, "automation.syncLaps");
	CHECK(!writing());
	input(client, Json::array({message(0xB0, 0, 7, 0)})); // a MIDI control has no release (#2873)
	CHECK(writing());
	run(client, "transport.stop");
}

TEST_CASE("toggle, push button, relative and pick-up flags decide how a message changes a parameter", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	const TestTrack track = addTrack(client);
	setup(client,
		Json::array({control("noteOn", 36), control("cc", 10, true, true), control("cc", 11, true, false, true)}),
		Json::array({parameterAssignment(track.position, "mute", true, true),
			parameterAssignment(track.position, "pan"), parameterAssignment(track.position, "pan")}));
	const auto mute = [&] { return parameterOf(client, track, "mute").at("value").get<double>(); };

	// A note-on toggles Mute and its release (a note-on with velocity 0, or a note-off) leaves it alone.
	CHECK(mute() == 0.0);
	input(client, Json::array({message(0x90, 0, 36, 100)}));
	CHECK(mute() == 1.0);
	input(client, Json::array({message(0x90, 0, 36, 0)}));
	CHECK(mute() == 1.0);
	input(client, Json::array({message(0x80, 0, 36, 0)}));
	CHECK(mute() == 1.0);
	input(client, Json::array({message(0x90, 0, 36, 100), message(0x80, 0, 36, 0)}));
	CHECK(mute() == 0.0);

	// A relative control moves the parameter by its turns: bit 6 is the direction.
	input(client, Json::array({message(0xB0, 0, 10, 1)}));
	CHECK(panOf(client, track) == Approx(2.0 / 127.0));
	input(client, Json::array({message(0xB0, 0, 10, 0x40 | 3)}));
	CHECK(panOf(client, track) == Approx(-4.0 / 127.0));

	// A control with pick-up waits until it reaches the parameter's value, coming from below or from above.
	run(client, "parameter.set", {{"channel", track.channel}, {"target", {{"type", "pan"}}}, {"value", 0.0}});
	input(client, Json::array({message(0xB0, 0, 11, 0), message(0xB0, 0, 11, 30)}));
	CHECK(panOf(client, track) == Approx(0.0));
	input(client, Json::array({message(0xB0, 0, 11, 100)}));
	CHECK(panOf(client, track) == Approx((100.0 / 127.0 * 2.0) - 1.0));
	input(client, Json::array({message(0xB0, 0, 11, 120)}));
	CHECK(panOf(client, track) == Approx((120.0 / 127.0 * 2.0) - 1.0));
}

TEST_CASE("a command assignment runs an engine command, and banks switch with one", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	const TestTrack track = addTrack(client);
	const Json controls = Json::array({control("noteOn", 36), control("noteOn", 37), control("noteOn", 38)});
	run(client, "genericRemote.set",
		{{"controls", controls},
			{"banks",
				Json::array({Json{{"name", "Mix"},
								 {"assignments",
									 Json::array({commandAssignment("genericRemote.set", {{"bank", 1}}), nullptr,
										 commandAssignment("no.such.command", Json::object())})}},
					Json{{"name", "Pan"},
						{"assignments",
							Json::array({commandAssignment("genericRemote.set", {{"bank", 0}}),
								parameterAssignment(track.position, "pan"), nullptr})}}})},
			{"bank", 0}});
	Client listener(engine);

	// The second control does nothing in the first bank; the first switches to the second, and the release is ignored.
	input(client, Json::array({message(0x90, 0, 37, 127)}));
	CHECK(panOf(client, track) == Approx(0.0));
	input(client, Json::array({message(0x90, 0, 36, 127), message(0x90, 0, 36, 0)}));
	CHECK(run(client, "genericRemote.setup").at("bank") == 1);
	input(client, Json::array({message(0x90, 0, 37, 127)}));
	CHECK(panOf(client, track) == Approx(1.0));
	input(client, Json::array({message(0x90, 0, 36, 127)}));
	CHECK(run(client, "genericRemote.setup").at("bank") == 0);

	// A command that fails is announced and the other messages go on.
	while (listener.poll())
	{
	}
	input(client, Json::array({message(0x90, 0, 38, 127), message(0x90, 0, 36, 127)}));
	CHECK(run(client, "genericRemote.setup").at("bank") == 1);
	bool failed = false;
	while (const auto polled = listener.poll())
		if (const auto* event = std::get_if<Event>(&*polled); event != nullptr && event->name == "genericRemote.failed")
		{
			failed = true;
			CHECK(event->data.at("control") == 2);
			CHECK(event->data.at("command") == "no.such.command");
		}
	CHECK(failed);
}

TEST_CASE("every status of the table matches its message", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	const TestTrack track = addTrack(client);
	Json noAddress = control("pitchBend", 0, true, false, false, 16383);
	noAddress["channel"] = 2;
	setup(client,
		Json::array({noAddress, control("channelPressure", 0), control("polyPressure", 60), control("programChange", 0),
			control("programChangeTrigger", 5), control("noteOff", 61)}),
		Json::array({parameterAssignment(track.position, "pan"), parameterAssignment(track.position, "pan"),
			parameterAssignment(track.position, "pan"), parameterAssignment(track.position, "pan"),
			parameterAssignment(track.position, "pan"), parameterAssignment(track.position, "pan")}));

	// Pitch bend is 14 bits, low byte first, on its channel.
	input(client, Json::array({message(0xE0, 0, 127, 127)}));
	CHECK(panOf(client, track) == Approx(0.0));
	input(client, Json::array({message(0xE0, 2, 127, 127)}));
	CHECK(panOf(client, track) == Approx(1.0));
	input(client, Json::array({message(0xE0, 2, 0, 0)}));
	CHECK(panOf(client, track) == Approx(-1.0));
	input(client, Json::array({message(0xE0, 2, 0, 64)}));
	CHECK(panOf(client, track) == Approx((8192.0 / 16383.0 * 2.0) - 1.0));
	input(client, Json::array({message(0xD0, 0, 127)}));
	CHECK(panOf(client, track) == Approx(1.0));
	input(client, Json::array({message(0xA0, 0, 59, 0), message(0xA0, 0, 60, 0)}));
	CHECK(panOf(client, track) == Approx(-1.0));
	input(client, Json::array({message(0xC0, 0, 127)}));
	CHECK(panOf(client, track) == Approx(1.0));        // programChange: the program number is the value
	input(client, Json::array({message(0xC0, 0, 5)})); // programChangeTrigger 5, and programChange 5
	CHECK(panOf(client, track) == Approx(1.0));        // the trigger is the last one that set it, at the maximum
	input(client, Json::array({message(0x80, 0, 61, 0)}));
	CHECK(panOf(client, track) == Approx(-1.0)); // noteOff: the release velocity
}

TEST_CASE("genericRemote.learn takes a control's message from the input", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	const TestTrack track = addTrack(client);
	setup(client, Json::array({control("cc", 1)}), Json::array({parameterAssignment(track.position, "pan")}));
	Client listener(engine);
	const auto learned = [&](const Json& events)
	{
		run(client, "genericRemote.learn", {{"control", 0}});
		input(client, events);
		CHECK(run(client, "genericRemote.setup").at("learn").is_null());
		return run(client, "genericRemote.setup").at("controls")[0];
	};

	// A control change, from the first message that comes; what selects an NRPN or RPN is passed by.
	Json learnedControl = learned(Json::array({message(0xB0, 0, 99, 1), message(0xB0, 3, 20, 5)}));
	CHECK(learnedControl.at("status") == "cc");
	CHECK(learnedControl.at("channel") == 3);
	CHECK(learnedControl.at("address") == 20);
	CHECK(learnedControl.at("maxValue") == 127);
	bool announced = false;
	while (const auto polled = listener.poll())
		if (const auto* event = std::get_if<Event>(&*polled);
			event != nullptr && event->name == "genericRemote.changed" && event->data.at("learn").is_null())
			announced = true;
	CHECK(announced);

	// A note-off, a note-on with velocity 0 and a plain program change don't count; a note-on does.
	learnedControl = learned(Json::array({message(0x80, 0, 40, 0), message(0x90, 0, 41, 0), message(0x90, 1, 42, 90)}));
	CHECK(learnedControl.at("status") == "noteOn");
	CHECK(learnedControl.at("channel") == 1);
	CHECK(learnedControl.at("address") == 42);

	// A program change is learned as a trigger of its program (p. 1095).
	learnedControl = learned(Json::array({message(0xC0, 0, 9)}));
	CHECK(learnedControl.at("status") == "programChangeTrigger");
	CHECK(learnedControl.at("address") == 9);

	// Pitch bend has no address and 14 bits.
	learnedControl = learned(Json::array({message(0xE0, 0, 1, 2)}));
	CHECK(learnedControl.at("status") == "pitchBend");
	CHECK(learnedControl.at("address") == 0);
	CHECK(learnedControl.at("maxValue") == 16383);

	// An NRPN is learned from its first data entry, then its data entries drive the control over 14 bits.
	learnedControl = learned(Json::array({message(0xB0, 0, 99, 1), message(0xB0, 0, 98, 2), message(0xB0, 0, 6, 3)}));
	CHECK(learnedControl.at("status") == "nrpn");
	CHECK(learnedControl.at("address") == (1 << 7 | 2));
	CHECK(learnedControl.at("maxValue") == 16383);
	input(client,
		Json::array(
			{message(0xB0, 0, 99, 1), message(0xB0, 0, 98, 2), message(0xB0, 0, 6, 127), message(0xB0, 0, 38, 127)}));
	CHECK(panOf(client, track) == Approx(1.0));
	input(client,
		Json::array(
			{message(0xB0, 0, 99, 1), message(0xB0, 0, 98, 3), message(0xB0, 0, 6, 0), message(0xB0, 0, 38, 0)}));
	CHECK(panOf(client, track) == Approx(1.0)); // another NRPN
	input(client, Json::array({message(0xB0, 0, 98, 2), message(0xB0, 0, 6, 0), message(0xB0, 0, 38, 0)}));
	CHECK(panOf(client, track) == Approx(-1.0));

	// An RPN is told from an NRPN of the same numbers.
	run(client, "genericRemote.set", {{"controls", Json::array({control("rpn", 2, true, false, false, 16383)})}});
	input(client,
		Json::array(
			{message(0xB0, 0, 99, 0), message(0xB0, 0, 98, 2), message(0xB0, 0, 6, 127), message(0xB0, 0, 38, 127)}));
	CHECK(panOf(client, track) == Approx(-1.0));
	input(client,
		Json::array(
			{message(0xB0, 0, 101, 0), message(0xB0, 0, 100, 2), message(0xB0, 0, 6, 127), message(0xB0, 0, 38, 127)}));
	CHECK(panOf(client, track) == Approx(1.0));
}

TEST_CASE("the generic remote's MIDI input changes parameters while the engine renders", "[integration]")
{
	auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
	gnubase::midi::DummyBackend& backend = *dummy;
	backend.addLoopback("Keys");
	std::vector<std::unique_ptr<gnubase::midi::Backend>> midi;
	midi.push_back(std::move(dummy));
	Engine engine(gnubase::audio::makeBackends(), {}, std::move(midi));
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	run(client, "midi.ports");
	const auto keys = backend.openOutput("Keys");
	const auto send = [&](uint8_t status, uint8_t data1, uint8_t data2)
	{
		gnubase::audio::MidiMessage message;
		message.size = status == 0xC0 || status == 0xD0 ? 2 : 3;
		message.bytes = {status, data1, data2};
		keys->send(message, gnubase::hostTime() - 1000000000);
		run(client, "audio.render", {{"frames", 64}});
	};
	const TestTrack track = addTrack(client);
	setup(client, Json::array({control("cc", 7), control("noteOn", 36), control("programChangeTrigger", 3)}),
		Json::array({parameterAssignment(track.position, "pan"),
			parameterAssignment(track.position, "mute", true, true), parameterAssignment(track.position, "pan")}),
		"dummy/in/Keys");

	send(0xB0, 7, 127);
	CHECK(panOf(client, track) == Approx(1.0));
	send(0xB0, 7, 0);
	CHECK(panOf(client, track) == Approx(-1.0));
	send(0x90, 36, 100);
	send(0x80, 36, 0);
	CHECK(parameterOf(client, track, "mute").at("value").get<double>() == 1.0);
	send(0xC0, 3, 0);
	CHECK(panOf(client, track) == Approx(1.0));

	// With no input, the port's messages stay out of it.
	run(client, "genericRemote.set", {{"input", ""}});
	send(0xB0, 7, 0);
	CHECK(panOf(client, track) == Approx(1.0));
}

TEST_CASE(
	"a generic remote assignment names a channel by its position, which another project's tracks answer to", "[unit]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	const TestTrack first = addTrack(client);
	const TestTrack second = addTrack(client);
	REQUIRE(second.position == 1);
	setup(client, Json::array({control("cc", 1)}), Json::array({parameterAssignment(second.position, "pan")}));
	input(client, Json::array({message(0xB0, 0, 1, 127)}));
	CHECK(panOf(client, first) == Approx(0.0));
	CHECK(panOf(client, second) == Approx(1.0));

	// A new project numbers its objects from 1 again, and the setup stays: the control changes the second channel
	// there, not the track or channel that has the first project's id.
	run(client, "project.new");
	const TestTrack a = addTrack(client);
	const TestTrack b = addTrack(client);
	const TestTrack c = addTrack(client);
	REQUIRE(b.position == 1);
	input(client, Json::array({message(0xB0, 0, 1, 0)}));
	CHECK(panOf(client, a) == Approx(0.0));
	CHECK(panOf(client, b) == Approx(-1.0));
	CHECK(panOf(client, c) == Approx(0.0));

	// The channel follows the track list's order, and a position past the last channel does nothing.
	run(client, "track.move", {{"track", c.track}, {"parent", 0}, {"index", 0}});
	input(client, Json::array({message(0xB0, 0, 1, 127)}));
	CHECK(panOf(client, c) == Approx(0.0));
	CHECK(panOf(client, a) == Approx(1.0));
	CHECK(panOf(client, b) == Approx(-1.0));
	setup(client, Json::array({control("cc", 1)}), Json::array({parameterAssignment(7, "pan")}));
	input(client, Json::array({message(0xB0, 0, 1, 0)}));
	CHECK(panOf(client, a) == Approx(1.0));
	CHECK(panOf(client, b) == Approx(-1.0));
}

TEST_CASE("a control with Transmit shows its parameter's value on the device's MIDI output", "[integration]")
{
	Device device;
	Client& client = *device.client;
	const TestTrack track = addTrack(client);
	const TestTrack other = addTrack(client);
	const Json mute = parameterAssignment(nullptr, "mute", true, true);
	const Json pan = parameterAssignment(track.position, "pan");
	Json bend = transmitting(control("pitchBend", 0, true, false, false, 16383));
	bend["channel"] = 2;
	setup(client,
		Json::array({transmitting(control("cc", 7)), transmitting(control("noteOn", 36)), bend, control("cc", 9),
			transmitting(control("nrpn", 300, true, false, false, 16383))}),
		Json::array({pan, mute, pan, pan, pan}), "dummy/in/Keys");
	CHECK(device.sent().empty()); // no output yet

	// The output gets where every control with Transmit stands, 0 for the focused track's while there is none.
	run(client, "genericRemote.set", {{"output", "dummy/out/Lights"}});
	CHECK(device.sent() ==
		std::vector<Bytes>{
			{0xB0, 7, 64}, {0x90, 36, 0}, {0xE2, 0, 64}, {0xB0, 99, 2}, {0xB0, 98, 44}, {0xB0, 6, 64}, {0xB0, 38, 0}});

	// A change from anywhere goes to the controls that show the parameter, and what doesn't change sends nothing.
	run(client, "parameter.set", {{"channel", track.channel}, {"target", {{"type", "pan"}}}, {"value", 1.0}});
	CHECK(device.sent() ==
		std::vector<Bytes>{
			{0xB0, 7, 127}, {0xE2, 127, 127}, {0xB0, 99, 2}, {0xB0, 98, 44}, {0xB0, 6, 127}, {0xB0, 38, 127}});
	run(client, "parameter.set", {{"channel", other.channel}, {"target", {{"type", "pan"}}}, {"value", 1.0}});
	CHECK(device.sent().empty());

	// The control that moved has the value already; undo takes it back.
	input(client, Json::array({message(0xB0, 0, 7, 0)}));
	CHECK(
		device.sent() == std::vector<Bytes>{{0xE2, 0, 0}, {0xB0, 99, 2}, {0xB0, 98, 44}, {0xB0, 6, 0}, {0xB0, 38, 0}});
	run(client, "history.undo");
	CHECK(device.sent().front() == Bytes{0xB0, 7, 127});

	// A button lights with the switch it toggles, and follows the focused track.
	run(client, "genericRemote.focus", {{"track", other.track}});
	input(client, Json::array({message(0x90, 0, 36, 127), message(0x80, 0, 36, 0)}));
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 36, 127}});
	run(client, "genericRemote.focus", {{"track", track.track}});
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 36, 0}});

	// The device unplugged and back gets everything again.
	device.input.reset();
	device.backend->removeLoopback("Lights");
	run(client, "midi.refresh");
	gnubase::test::whileCommandsHeld(*device.engine,
		[&]
		{
			device.backend->addLoopback("Lights");
			device.listen();
		});
	run(client, "midi.refresh");
	CHECK(device.sent().size() == 7);
}

TEST_CASE("the generic remote's feedback follows what the automation plays", "[integration]")
{
	Device device;
	Client& client = *device.client;
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const TestTrack track = addTrack(client);
	setup(client, Json::array({transmitting(control("cc", 7))}),
		Json::array({parameterAssignment(track.position, "pan")}));
	run(client, "genericRemote.set", {{"output", "dummy/out/Lights"}});
	CHECK(device.sent() == std::vector<Bytes>{{0xB0, 7, 64}});
	const Json lane = run(client, "automationLane.add", {{"track", track.track}, {"target", {{"type", "pan"}}}});
	run(client, "automationPoint.add",
		{{"lane", lane.at("lane").at("id")}, {"points", {{{"position", 0}, {"value", -1.0}}}}});
	CHECK(device.sent() == std::vector<Bytes>{{0xB0, 7, 0}});
	CHECK(panOf(client, track) == Approx(0.0)); // the static value stays
}

TEST_CASE("relative, toggle and pick-up controls start from what the automation plays", "[integration]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const TestTrack track = addTrack(client);
	const TestTrack linked = addTrack(client);
	run(client, "linkGroup.add", {{"channels", {track.channel, linked.channel}}, {"pan", true}});
	setup(client,
		Json::array({control("noteOn", 36), control("cc", 10, true, true), control("cc", 11, true, false, true)}),
		Json::array({parameterAssignment(track.position, "mute", true, true),
			parameterAssignment(track.position, "pan"), parameterAssignment(track.position, "pan")}));
	const auto play = [&](const char* type, double value)
	{
		const Json lane =
			run(client, "automationLane.add", {{"track", track.track}, {"target", {{"type", type}}}}).at("lane");
		run(client, "automationPoint.add",
			{{"lane", lane.at("id")}, {"points", {{{"position", 0}, {"value", value}, {"shape", "step"}}}}});
		return lane.at("id").get<ObjectId>();
	};
	const ObjectId pan = play("pan", 0.5);
	play("mute", 1.0);
	const double step = 2.0 / 127.0;

	// One turn from the played value, by which the linked channel moves too; several in one call add up.
	input(client, Json::array({message(0xB0, 0, 10, 1)}));
	CHECK(panOf(client, track) == Approx(0.5 + step));
	CHECK(panOf(client, linked) == Approx(step));
	input(client, Json::array({message(0xB0, 0, 10, 1), message(0xB0, 0, 10, 1)}));
	CHECK(panOf(client, track) == Approx(0.5 + (2 * step)));
	CHECK(panOf(client, linked) == Approx(3 * step));

	// The played mute goes off, although the static one is.
	const auto mute = [&] { return parameterOf(client, track, "mute").at("value").get<double>(); };
	CHECK(mute() == 0.0);
	input(client, Json::array({message(0x90, 0, 36, 100)}));
	CHECK(mute() == 0.0);

	// Pick-up waits for the played value, 95.25 of 127, not for the static one.
	run(client, "parameter.set", {{"channel", track.channel}, {"target", {{"type", "pan"}}}, {"value", 0.0}});
	input(client, Json::array({message(0xB0, 0, 11, 0), message(0xB0, 0, 11, 90)}));
	CHECK(panOf(client, track) == Approx(0.0));
	input(client, Json::array({message(0xB0, 0, 11, 97), message(0xB0, 0, 11, 100)}));
	CHECK(panOf(client, track) == Approx((100.0 / 127.0 * 2.0) - 1.0));

	// While it writes, the control keeps what it picked up and the turns go on from what they wrote.
	run(client, "automationLane.set", {{"lane", pan}, {"write", true}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 640}});
	input(client, Json::array({message(0xB0, 0, 11, 90)}));
	for (const int value : {80, 70, 90, 110})
	{
		run(client, "audio.render", {{"frames", 640}});
		input(client, Json::array({message(0xB0, 0, 11, value)}));
		CHECK(panOf(client, track) == Approx((value / 127.0 * 2.0) - 1.0));
	}
	for (int turn = 1; turn <= 3; ++turn)
	{
		run(client, "audio.render", {{"frames", 640}});
		input(client, Json::array({message(0xB0, 0, 10, 1)}));
		CHECK(panOf(client, track) == Approx((110.0 / 127.0 * 2.0) - 1.0 + (turn * step)));
	}
	run(client, "transport.stop");
}

TEST_CASE("controls of a MIDI track's volume and pan start from what the automation plays", "[integration]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const TestTrack track = addMidiTrack(client);
	setup(client,
		Json::array({control("cc", 1, true, true), control("cc", 2, true, true, false, 381),
			control("cc", 3, true, false, true), control("noteOn", 36)}),
		Json::array({parameterAssignment(track.position, "volume"), parameterAssignment(track.position, "volume"),
			parameterAssignment(track.position, "volume"), parameterAssignment(track.position, "pan", true, true)}));
	run(client, "channel.set", {{"channel", track.channel}, {"midiVolume", 20}, {"midiPan", 20}});
	for (const int controller : {7, 10})
	{
		const Json lane = run(client, "automationLane.add",
			{{"track", track.track}, {"target", {{"type", "controller"}, {"number", controller}}}});
		run(client, "automationPoint.add",
			{{"lane", lane.at("lane").at("id")},
				{"points", {{{"position", 0}, {"value", 100.0 / 127.0}, {"shape", "step"}}}}});
	}
	const auto volume = [&] { return midiOf(client, track, "midiVolume"); };
	CHECK(volume() == 20);

	// One turn from the played value; several in one call add up.
	input(client, Json::array({message(0xB0, 0, 1, 1)}));
	CHECK(volume() == 101);
	input(client, Json::array({message(0xB0, 0, 1, 1), message(0xB0, 0, 1, 1)}));
	CHECK(volume() == 102);

	// Turns of a third of a step add up from the played value too, in one call and over several.
	input(client, Json(5, message(0xB0, 0, 2, 0x41)));
	CHECK(volume() == 98);
	run(client, "channel.set", {{"channel", track.channel}, {"midiVolume", 20}});
	int turns = 0;
	for (; turns < 3 && volume() == 20; ++turns)
		input(client, Json::array({message(0xB0, 0, 2, 0x41)}));
	CHECK(volume() == 99);
	CHECK(turns == 2);

	// The played pan is right of the center, the static one left of it.
	input(client, Json::array({message(0x90, 0, 36, 100)}));
	CHECK(midiOf(client, track, "midiPan") == 0);

	// Pick-up waits for the played value, not for the static one.
	run(client, "channel.set", {{"channel", track.channel}, {"midiVolume", 20}});
	input(client, Json::array({message(0xB0, 0, 3, 0), message(0xB0, 0, 3, 90)}));
	CHECK(volume() == 20);
	input(client, Json::array({message(0xB0, 0, 3, 105)}));
	CHECK(volume() == 105);
}

TEST_CASE("a smart switch switches back when its button was held for the delay", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	const TestTrack track = addTrack(client);
	setup(client, Json::array({control("noteOn", 36)}),
		Json::array({parameterAssignment(track.position, "mute", true, true)}));
	const Json down = Json::array({message(0x90, 0, 36, 127)});
	const Json up = Json::array({message(0x80, 0, 36, 0)});
	const auto muted = [&] { return parameterOf(client, track, "mute").at("value").get<double>() == 1.0; };

	// Without a delay the button latches however long it is held.
	inputAt(client, 0.0, down);
	inputAt(client, 5000.0, up);
	CHECK(muted());
	run(client, "genericRemote.set", {{"smartSwitchDelay", 300}});
	inputAt(client, 10000.0, down);
	CHECK(!muted());
	inputAt(client, 10299.0, up);
	CHECK(!muted());
	inputAt(client, 20000.0, down);
	CHECK(muted());
	inputAt(client, 20300.0, up);
	CHECK(!muted());
	inputAt(client, 30000.0, up); // a release without its press does nothing
	CHECK(!muted());
}

TEST_CASE("Enable Auto Select gives the track of the control that moved the focus", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	const TestTrack first = addTrack(client);
	const TestTrack second = addTrack(client);
	setup(client, Json::array({control("cc", 1), control("cc", 2), control("cc", 3)}),
		Json::array({parameterAssignment(first.position, "pan"), parameterAssignment(second.position, "pan"),
			parameterAssignment(nullptr, "pan")}));
	input(client, Json::array({message(0xB0, 0, 1, 0)}));
	CHECK(run(client, "genericRemote.setup").at("track").is_null());

	run(client, "genericRemote.set", {{"autoSelect", true}});
	while (client.poll())
	{
	}
	input(client, Json::array({message(0xB0, 0, 2, 0), message(0xB0, 0, 3, 127)}));
	CHECK(run(client, "genericRemote.setup").at("track") == second.track);
	CHECK(panOf(client, second) == Approx(1.0)); // the Selected assignment follows at once
	CHECK(panOf(client, first) == Approx(-1.0));
	std::vector<Json> selected;
	while (const auto next = client.poll())
		if (const auto* event = std::get_if<Event>(&*next);
			event != nullptr && event->name == "genericRemote.autoSelected")
			selected.push_back(event->data);
	CHECK(selected == std::vector<Json>{{{"track", second.track}}});

	// A Selected change before the one that moves the focus still belongs to the track that was selected.
	input(client, Json::array({message(0xB0, 0, 3, 0), message(0xB0, 0, 1, 127)}));
	CHECK(run(client, "genericRemote.setup").at("track") == first.track);
	CHECK(panOf(client, second) == Approx(-1.0));
	CHECK(panOf(client, first) == Approx(1.0));
}

TEST_CASE("a Not Automated assignment changes its parameter without writing automation", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const TestTrack track = addTrack(client);
	run(client, "track.set", {{"track", track.track}, {"writeAutomation", true}});
	Json quiet = parameterAssignment(track.position, "pan");
	quiet["notAutomated"] = true;
	setup(client, Json::array({control("cc", 1), control("cc", 2)}),
		Json::array({quiet, parameterAssignment(track.position, "pan")}));
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 64}});
	const auto lanes = [&] { return run(client, "project.get").at("automation").size(); };
	const size_t before = lanes();
	input(client, Json::array({message(0xB0, 0, 1, 127)}));
	CHECK(panOf(client, track) == Approx(1.0));
	CHECK(lanes() == before);
	input(client, Json::array({message(0xB0, 0, 2, 0)}));
	CHECK(lanes() == before + 1);
}

TEST_CASE("assignments reach the global quick controls and the commands of the user interface", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	const Json synth = run(client, "track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	const Json quick = {{"target", {{"type", "quickControl"}, {"slot", 0}}}, {"pushButton", false}, {"toggle", false}};
	const Json zoom = {
		{"target", {{"type", "uiCommand"}, {"command", "view.zoomIn"}}}, {"pushButton", true}, {"toggle", false}};
	setup(client, Json::array({control("cc", 1), control("cc", 2)}), Json::array({quick, zoom}));
	const auto level = [&]
	{
		const Json slot =
			run(client, "quickControl.globalList", {{"track", synth.at("track").at("id")}}).at("quickControls")[0];
		return (slot.at("value").get<double>() - slot.at("minimum").get<double>()) /
			(slot.at("maximum").get<double>() - slot.at("minimum").get<double>());
	};
	const double before = level();
	input(client, Json::array({message(0xB0, 0, 1, 0)}));
	CHECK(level() == Approx(before)); // no instrument has the focus
	run(client, "quickControl.globalRemoteFocus", {{"track", synth.at("track").at("id")}});
	input(client, Json::array({message(0xB0, 0, 1, 0)}));
	CHECK(level() == Approx(0.0));
	input(client, Json::array({message(0xB0, 0, 1, 127)}));
	CHECK(level() == Approx(1.0));

	while (client.poll())
	{
	}
	input(client, Json::array({message(0xB0, 0, 2, 127), message(0xB0, 0, 2, 0)}));
	std::vector<Json> commands;
	while (const auto next = client.poll())
		if (const auto* event = std::get_if<Event>(&*next);
			event != nullptr && event->name == "genericRemote.uiCommand")
			commands.push_back(event->data);
	CHECK(commands == std::vector<Json>{{{"control", 1}, {"command", "view.zoomIn"}, {"parameters", Json::object()}}});

	CHECK_THAT(reject(client, "genericRemote.set",
				   {{"banks",
					   Json::array({Json{{"name", "x"},
						   {"assignments",
							   Json::array({Json{{"target", {{"type", "quickControl"}}}, {"pushButton", false},
												{"toggle", false}},
								   nullptr})}}})}}),
		ContainsSubstring("slot"));
}

TEST_CASE("the generic remote's setup file brings its controls and banks back", "[unit]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	Json quiet = parameterAssignment(3, "pan", false, true);
	quiet["notAutomated"] = true;
	const Json controls = Json::array(
		{transmitting(control("cc", 7)), control("nrpn", 300, false, true, true, 16383), control("noteOn", 36)});
	const Json banks =
		Json::array({Json{{"name", "Faders <1>"},
						 {"assignments", Json::array({quiet, nullptr, parameterAssignment(nullptr, "mute")})}},
			Json{{"name", "Bank 2"}, {"assignments", Json::array({nullptr, busAssignment("input", 1), nullptr})}}});
	run(client, "genericRemote.set",
		{{"input", "dummy/in/Keys"}, {"controls", controls}, {"banks", banks}, {"bank", 1}});
	const std::string file = (dir.path() / "remote.xml").u8string();
	run(client, "genericRemote.export", {{"path", file}});

	run(client, "genericRemote.set",
		{{"input", "dummy/in/Other"}, {"controls", Json::array()},
			{"banks", Json::array({Json{{"name", "Empty"}, {"assignments", Json::array()}}})}, {"bank", 0}});
	const Json imported = run(client, "genericRemote.import", {{"path", file}});
	CHECK(imported.at("controls") == controls);
	CHECK(imported.at("banks") == banks);
	CHECK(imported.at("bank") == 0);
	CHECK(imported.at("input") == "dummy/in/Other"); // the ports are this machine's

	// A file that isn't a setup, or whose values don't fit, changes nothing.
	const auto write = [&](const std::string& text)
	{
		std::ofstream out(dir.path() / "broken.xml", std::ios::binary);
		out << text;
	};
	const std::string broken = (dir.path() / "broken.xml").u8string();
	CHECK_THAT(reject(client, "genericRemote.import", {{"path", broken}}), ContainsSubstring("open"));
	write("<MidiDevices/>");
	CHECK_THAT(reject(client, "genericRemote.import", {{"path", broken}}), ContainsSubstring("setup"));
	write(
		R"(<GenericRemote><Control name="a" status="sysex" channel="0" address="1" maxValue="127"/></GenericRemote>)");
	reject(client, "genericRemote.import", {{"path", broken}});
	write(R"(<GenericRemote><Bank name="a"><Assignment target="{"/></Bank></GenericRemote>)");
	CHECK_THAT(reject(client, "genericRemote.import", {{"path", broken}}), ContainsSubstring("assignment"));
	CHECK(run(client, "genericRemote.setup").at("banks") == banks);
}

TEST_CASE("a setup saved before the MIDI output and the new flags loads with them off", "[unit]")
{
	const gnubase::test::TempDir dir;
	{
		std::ofstream out(dir.path() / "generic-remote.json", std::ios::binary);
		out << R"({"version": 1, "values": {"genericRemote.setup": {"input": "dummy/in/Keys", "bank": 0,
			"controls": [{"name": "Fader", "status": "cc", "channel": 0, "address": 7, "maxValue": 127,
				"receive": true, "relative": false, "pickup": false}],
			"banks": [{"name": "Bank 1", "assignments": [{"target": {"type": "parameter", "channel": 0,
				"target": {"type": "pan"}}, "pushButton": false, "toggle": false}]}]}}})";
	}
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	const Json loaded = run(client, "genericRemote.setup");
	CHECK(loaded.at("output") == "");
	CHECK(loaded.at("autoSelect") == false);
	CHECK(loaded.at("smartSwitchDelay") == 0);
	REQUIRE(loaded.at("controls").size() == 1);
	CHECK(loaded.at("controls")[0].at("transmit") == false);
	CHECK(loaded.at("banks")[0].at("assignments")[0].at("notAutomated") == false);
}

TEST_CASE("a control moves the volume of a bus, named by its position among the busses of its direction", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	const TestTrack track = addTrack(client);
	const ObjectId second = addBus(client, {{"direction", "output"}});
	const ObjectId in = addBus(client, {{"direction", "input"}});
	const ObjectId first = bussesOf(client, "output").front();
	REQUIRE(first != second);
	// A bus just added is the last one of its direction.
	const auto last = [&](const char* direction) { return static_cast<int>(bussesOf(client, direction).size()) - 1; };
	const double top = run(client, "project.get").at("maxVolume").get<double>();
	const auto volume = [&](double position) { return Approx(-144.0 + ((top + 144.0) * position)); };
	setup(client,
		Json::array({control("cc", 1), control("pitchBend", 0, true, false, false, 16383), control("cc", 3),
			control("cc", 4, true, true), control("cc", 5, true, false, true)}),
		Json::array({busAssignment("output", 0), busAssignment("output", last("output")),
			busAssignment("input", last("input")), busAssignment("output", 0), busAssignment("output", 0)}));
	run(client, "genericRemote.set", {{"autoSelect", true}});

	// Over the fader's range, from silence to the project's maximum volume, in 7 or 14 bits.
	input(client, Json::array({message(0xB0, 0, 1, 127)}));
	CHECK(volumeOf(client, first) == volume(1.0));
	input(client, Json::array({message(0xB0, 0, 1, 0)}));
	CHECK(volumeOf(client, first) == volume(0.0));
	input(client, Json::array({message(0xE0, 0, 1, 100)}));
	CHECK(volumeOf(client, second) == volume(12801.0 / 16383.0));
	input(client, Json::array({message(0xB0, 0, 3, 64)}));
	CHECK(volumeOf(client, in) == volume(64.0 / 127.0));
	CHECK(parameterOf(client, track, "volume").at("value") == 0.0);
	CHECK(run(client, "genericRemote.setup").at("track").is_null()); // a bus has no track for Auto Select

	// Relative, one undo step per movement and pick-up, as for a channel's parameters.
	inputAt(client, 100000.0, Json::array({message(0xB0, 0, 4, 10), message(0xB0, 0, 4, 0x40 | 5)}));
	CHECK(volumeOf(client, first) == volume(5.0 / 127.0));
	run(client, "history.undo");
	CHECK(volumeOf(client, first) == volume(0.0));
	run(client, "bus.set", {{"bus", first}, {"volume", 0.0}});
	input(client, Json::array({message(0xB0, 0, 5, 0), message(0xB0, 0, 5, 60)}));
	CHECK(volumeOf(client, first) == 0.0);
	input(client, Json::array({message(0xB0, 0, 5, 127)}));
	CHECK(volumeOf(client, first) == volume(1.0));

	// A child bus isn't counted, a removed bus moves those after it up, and a position past the last does nothing.
	run(client, "bus.set", {{"bus", second}, {"volume", 0.0}});
	const ObjectId child = addBus(client, {{"parent", first}, {"format", "mono"}, {"parentChannels", {0}}});
	const ObjectId third = addBus(client, {{"direction", "output"}});
	const int position = last("output");
	setup(client, Json::array({control("cc", 1)}), Json::array({busAssignment("output", position)}));
	input(client, Json::array({message(0xB0, 0, 1, 0)}));
	CHECK(volumeOf(client, third) == volume(0.0));
	CHECK(volumeOf(client, child) == 0.0);
	run(client, "bus.remove", {{"bus", first}});
	const size_t steps = run(client, "history.get").at("position").get<size_t>();
	input(client, Json::array({message(0xB0, 0, 1, 127)}));
	CHECK(volumeOf(client, third) == volume(0.0));
	CHECK(volumeOf(client, second) == 0.0);
	CHECK(run(client, "history.get").at("position").get<size_t>() == steps);
	setup(client, Json::array({control("cc", 1)}), Json::array({busAssignment("output", position - 1)}));
	input(client, Json::array({message(0xB0, 0, 1, 127)}));
	CHECK(volumeOf(client, third) == volume(1.0));

	// Refused: a bus without its position, and what no bus has.
	const auto refused = [&](const Json& assignment)
	{
		return reject(client, "genericRemote.set",
			{{"banks", Json::array({Json{{"name", "x"}, {"assignments", Json::array({assignment})}}})}});
	};
	Json broken = busAssignment("output", 0);
	broken["target"]["channel"] = nullptr;
	CHECK_THAT(refused(broken), ContainsSubstring("position"));
	broken = busAssignment("output", 0);
	broken["target"]["target"] = {{"type", "pan"}};
	CHECK_THAT(refused(broken), ContainsSubstring("volume"));
}

TEST_CASE("a control moves a MIDI track's volume and pan, which are its MIDI controllers", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	const TestTrack track = addMidiTrack(client);
	setup(client,
		Json::array({control("cc", 1), control("cc", 2), control("cc", 3, true, false, true),
			control("cc", 4, true, true), control("pitchBend", 0, true, false, false, 16383)}),
		Json::array({parameterAssignment(track.position, "volume"), parameterAssignment(nullptr, "pan"),
			parameterAssignment(track.position, "volume"), parameterAssignment(track.position, "pan"),
			parameterAssignment(track.position, "volume")}));
	run(client, "genericRemote.focus", {{"track", track.track}});
	REQUIRE(midiOf(client, track, "midiVolume").is_null());

	// Without a value the volume counts as the top and the pan as the center: pick-up and turns start there.
	input(client, Json::array({message(0xB0, 0, 3, 0), message(0xB0, 0, 3, 100)}));
	CHECK(midiOf(client, track, "midiVolume").is_null());
	input(client, Json::array({message(0xB0, 0, 4, 3)}));
	CHECK(midiOf(client, track, "midiPan") == 67);
	input(client, Json::array({message(0xB0, 0, 3, 127), message(0xB0, 0, 3, 90)}));
	CHECK(midiOf(client, track, "midiVolume") == 90);

	// Seven bits go through as they are, fourteen are rounded, and a movement is one undo step.
	inputAt(client, 100000.0, Json::array({message(0xB0, 0, 1, 33), message(0xB0, 0, 2, 0), message(0xB0, 0, 1, 34)}));
	CHECK(midiOf(client, track, "midiVolume") == 34);
	CHECK(midiOf(client, track, "midiPan") == 0);
	run(client, "history.undo");
	CHECK(midiOf(client, track, "midiVolume") == 90);
	CHECK(midiOf(client, track, "midiPan") == 67);
	input(client, Json::array({message(0xE0, 0, 0, 64)}));
	CHECK(midiOf(client, track, "midiVolume") == 64);

	// What a MIDI channel lacks still does nothing.
	setup(client, Json::array({control("cc", 1)}), Json::array({parameterAssignment(track.position, "panLeft")}));
	input(client, Json::array({message(0xB0, 0, 1, 1)}));
	CHECK(midiOf(client, track, "midiPan") == 67);
}

TEST_CASE(
	"faders on the MIDI input move an output bus and a MIDI track, and get both back with Transmit", "[integration]")
{
	Device device;
	Client& client = *device.client;
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	run(client, "midi.ports");
	const auto keys = device.backend->openOutput("Keys");
	const auto send = [&](uint8_t status, uint8_t data1, uint8_t data2)
	{
		gnubase::audio::MidiMessage message;
		message.size = 3;
		message.bytes = {status, data1, data2};
		keys->send(message, gnubase::hostTime() - 1000000000);
		run(client, "audio.render", {{"frames", 64}});
	};
	const TestTrack track = addMidiTrack(client);
	const ObjectId bus = bussesOf(client, "output").front();
	const double top = run(client, "project.get").at("maxVolume").get<double>();
	setup(client,
		Json::array({transmitting(control("cc", 1)), transmitting(control("cc", 2)),
			transmitting(control("pitchBend", 0, true, false, false, 16383))}),
		Json::array({busAssignment("output", 0), parameterAssignment(track.position, "volume"),
			parameterAssignment(track.position, "pan")}),
		"dummy/in/Keys");
	run(client, "genericRemote.set", {{"output", "dummy/out/Lights"}});
	const auto shown = [&](double volume)
	{ return static_cast<int>(std::lround((volume + 144.0) / (top + 144.0) * 127.0)); };
	const int center = static_cast<int>(std::lround(64.0 / 127.0 * 16383.0));
	CHECK(
		device.sent() == std::vector<Bytes>{{0xB0, 1, shown(0.0)}, {0xB0, 2, 127}, {0xE0, center & 0x7F, center >> 7}});

	// The controls that move get no echo, the 14-bit one neither, although the pan keeps only 7 bits of its value.
	send(0xB0, 1, 60);
	CHECK(volumeOf(client, bus) == Approx(-144.0 + ((top + 144.0) * 60.0 / 127.0)));
	send(0xB0, 2, 80);
	CHECK(midiOf(client, track, "midiVolume") == 80);
	send(0xE0, 1, 20);
	CHECK(midiOf(client, track, "midiPan") == 20);
	CHECK(device.sent().empty());

	// Changes elsewhere come back, and so does undo.
	Client other(*device.engine);
	run(other, "bus.set", {{"bus", bus}, {"volume", -12.0}});
	CHECK(device.sent() == std::vector<Bytes>{{0xB0, 1, shown(-12.0)}});
	run(other, "channel.set", {{"channel", track.channel}, {"midiVolume", 5}, {"midiPan", 127}});
	CHECK(device.sent() == std::vector<Bytes>{{0xB0, 2, 5}, {0xE0, 127, 127}});
	run(other, "history.undo");
	CHECK(device.sent() == std::vector<Bytes>{{0xB0, 2, 80}, {0xE0, 20, 20}});

	// What the MIDI track's automation plays shows, too.
	const Json lane = run(
		client, "automationLane.add", {{"track", track.track}, {"target", {{"type", "controller"}, {"number", 7}}}});
	run(client, "automationPoint.add",
		{{"lane", lane.at("lane").at("id")}, {"points", {{{"position", 0}, {"value", 0.0}}}}});
	CHECK(device.sent() == std::vector<Bytes>{{0xB0, 2, 0}});
	CHECK(midiOf(client, track, "midiVolume") == 80);

	// A new project shows at once, with 0 for the MIDI track that it hasn't.
	run(client, "project.new");
	const std::vector<Bytes> opened = device.sent();
	CHECK(std::find(opened.begin(), opened.end(), Bytes{0xE0, 0, 0}) != opened.end());
}

TEST_CASE("the lights of transport and metronome buttons with Transmit follow the program", "[integration]")
{
	Device device;
	Client& client = *device.client;
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	// The controls are the notes 1 to 9. The last two commands have no state to show.
	const Json functions = Json::array({commandAssignment("transport.play", Json::object()),
		commandAssignment("transport.toggle", Json::object()), toggling("cycle"), toggling("metronome"),
		toggling("record"), commandAssignment("transport.set", {{"lockRecord", true}}),
		commandAssignment("metronome.set", {{"countIn", {{"enabled", true}}}}),
		commandAssignment("history.undo", Json::object()), commandAssignment("transport.set", {{"left", "cursor"}})});
	Json controls = Json::array();
	Json none = Json::array();
	for (int note = 1; note <= 9; ++note)
	{
		controls.push_back(transmitting(control("noteOn", note)));
		none.push_back(nullptr);
	}
	run(client, "genericRemote.set",
		{{"controls", controls},
			{"banks",
				Json::array({Json{{"name", "Transport"}, {"assignments", functions}},
					Json{{"name", "Empty"}, {"assignments", none}}})},
			{"bank", 0}, {"output", "dummy/out/Lights"}});
	CHECK(device.sent() ==
		std::vector<Bytes>{
			{0x90, 1, 0}, {0x90, 2, 0}, {0x90, 3, 0}, {0x90, 4, 0}, {0x90, 5, 0}, {0x90, 6, 0}, {0x90, 7, 0}});

	// Another client starts and stops playback and recording, and switches the settings.
	Client other(*device.engine);
	run(other, "transport.play");
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 1, 127}, {0x90, 2, 127}});
	run(other, "transport.stop");
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 1, 0}, {0x90, 2, 0}});
	run(other, "transport.record");
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 1, 127}, {0x90, 2, 127}, {0x90, 5, 127}});
	run(other, "transport.stop");
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 1, 0}, {0x90, 2, 0}, {0x90, 5, 0}});
	run(other, "transport.toggle", {{"setting", "metronome"}});
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 4, 127}});
	run(other, "transport.set", {{"lockRecord", true}});
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 6, 127}});
	run(other, "metronome.set", {{"countIn", {{"enabled", true}}}});
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 7, 127}});

	// The button itself: a press lights it once, and its release changes nothing.
	input(client, Json::array({message(0x90, 0, 3, 127), message(0x90, 0, 3, 0)}));
	CHECK(run(client, "transport.get").at("cycle") == true);
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 3, 127}});

	// A bank without the functions turns their lights off, and the first bank turns them on again.
	run(client, "genericRemote.set", {{"bank", 1}});
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 3, 0}, {0x90, 4, 0}, {0x90, 6, 0}, {0x90, 7, 0}});
	run(client, "genericRemote.set", {{"bank", 0}});
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 3, 127}, {0x90, 4, 127}, {0x90, 6, 127}, {0x90, 7, 127}});
}

TEST_CASE(
	"the record light is on from the count-in or pre-roll on, until a punch out ends the recording", "[integration]")
{
	Device device;
	Client& client = *device.client;
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	run(client, "settings.set", {{"key", "audio.stopAfterPunchOut"}, {"value", true}});
	lights(client,
		Json::array({commandAssignment("transport.toggle", Json::object()), toggling("record"),
			commandAssignment("transport.set", {{"startMode", "cycleStart"}})}));
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 1, 0}, {0x90, 2, 0}, {0x90, 3, 0}});

	run(client, "metronome.set", {{"countIn", {{"enabled", true}, {"bars", 1}}}});
	run(client, "transport.record");
	CHECK(run(client, "transport.get").at("countingIn") == true);
	std::vector<Bytes> sent = device.sent();
	CHECK(std::find(sent.begin(), sent.end(), Bytes{0x90, 2, 127}) != sent.end());
	run(client, "transport.stop");
	sent = device.sent();
	CHECK(std::find(sent.begin(), sent.end(), Bytes{0x90, 2, 0}) != sent.end());
	run(client, "metronome.set", {{"countIn", {{"enabled", false}}}});

	// The engine itself starts and ends the recording at the locators, and stops after it.
	run(client, "transport.set",
		{{"left", 2400}, {"right", 4800}, {"punchIn", true}, {"punchOut", true}, {"preRoll", true},
			{"preRollAmount", 1200}});
	run(client, "transport.locate", {{"position", 2400}});
	run(client, "transport.record");
	CHECK(run(client, "transport.get").at("recording") == false);
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 1, 127}, {0x90, 2, 127}});
	run(client, "audio.render", {{"frames", 1920}});
	CHECK(run(client, "transport.get").at("recording") == true);
	CHECK(device.sent().empty());
	run(client, "audio.render", {{"frames", 4800}});
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 1, 0}, {0x90, 2, 0}});

	// A mode lights while it is the one that the command sets.
	run(client, "transport.set", {{"startMode", "cycleStart"}});
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 3, 127}});
	run(client, "transport.set", {{"startMode", "cursor"}});
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 3, 0}});
}

TEST_CASE("a device that sends its light's value back doesn't run the command again", "[unit]")
{
	Device device;
	Client& client = *device.client;
	device.engine->holdClock();
	lights(client, Json::array({toggling("cycle")}));
	const auto now = [&]
	{ return std::chrono::duration<double, std::milli>(device.engine->clock().now().time_since_epoch()).count(); };
	const auto cycle = [&] { return run(client, "transport.get").at("cycle") == true; };
	const auto press = [&](double time) { inputAt(client, time, Json::array({message(0x90, 0, 1, 127)})); };
	const auto release = [&](double time) { inputAt(client, time, Json::array({message(0x80, 0, 1, 0)})); };
	const auto pause = [&] { device.engine->advanceClock(std::chrono::seconds(1)); };

	// The light's 127 comes back once; the next press counts, and so does one with another value.
	press(now());
	press(now() + 5.0);
	CHECK(cycle());
	press(now() + 10.0);
	CHECK(!cycle());
	pause();
	run(client, "transport.set", {{"cycle", true}}); // from elsewhere
	press(now() + 5.0);
	CHECK(cycle());
	run(client, "transport.set", {{"cycle", false}});
	run(client, "transport.set", {{"cycle", true}});
	inputAt(client, now() + 5.0, Json::array({message(0x90, 0, 1, 100)}));
	CHECK(!cycle());
	pause();

	// From a device that sends nothing back, a second press counts: after the release, however soon, and after more
	// than 100 ms from a button that sends no release.
	press(now());
	release(now() + 30.0);
	press(now() + 60.0);
	CHECK(!cycle());
	pause();
	press(now());
	press(now() + 101.0);
	CHECK(!cycle());
	pause();

	// What came in before a busy engine lit the button is no echo, and the echo may still come.
	press(now() - 300.0);
	press(now() - 100.0);
	CHECK(!cycle());
	press(now() - 300.0);
	release(now() - 200.0);
	press(now() + 5.0);
	CHECK(cycle());
	release(now() + 10.0);
	pause();

	// Two buttons with one message: the device sends both lights' values back, and neither command runs again.
	run(client, "transport.set", {{"cycle", false}});
	const auto metronome = [&] { return run(client, "transport.get").at("metronome") == true; };
	Json dim = transmitting(control("noteOn", 1));
	dim["maxValue"] = 100;
	setup(client, Json::array({transmitting(control("noteOn", 1)), dim}),
		Json::array({toggling("cycle"), toggling("metronome")}));
	press(now());
	press(now() + 5.0);
	inputAt(client, now() + 6.0, Json::array({message(0x90, 0, 1, 100)}));
	CHECK(cycle());
	CHECK(metronome());
	press(now() + 10.0);
	CHECK(!cycle());
	CHECK(!metronome());
}

TEST_CASE("turns of a relative control that are smaller than a MIDI controller's step add up", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	const TestTrack track = addMidiTrack(client);
	const TestTrack other = addMidiTrack(client);
	const auto start = [&](const char* key, int value)
	{
		for (const TestTrack& each : {track, other})
			run(client, "channel.set", {{"channel", each.channel}, {key, value}});
	};
	double time = 100000.0;
	const auto turn = [&](int address, int value, int count)
	{
		Json events = Json::array();
		for (int each = 0; each < count; ++each)
			events.push_back(message(0xB0, 0, address, value));
		inputAt(client, time += 1000.0, events);
	};
	constexpr int up = 1;
	constexpr int down = 0x41;
	setup(client,
		Json::array({control("cc", 1, true, true, false, 254), control("cc", 2, true, true, false, 16383),
			control("cc", 3, true, true, false, 16383)}),
		Json::array({parameterAssignment(track.position, "volume"), parameterAssignment(track.position, "pan"),
			parameterAssignment(track.position, "volume")}));
	const auto volume = [&] { return midiOf(client, track, "midiVolume"); };
	const auto pan = [&] { return midiOf(client, track, "midiPan"); };

	// With 254 a step takes two turns, with 16383 it takes 129.
	turn(1, up, 1);
	CHECK(volume().is_null()); // at the top already
	start("midiVolume", 80);
	turn(1, down, 2);
	CHECK(volume() == 79);
	turn(1, down, 20);
	CHECK(volume() == 69);
	turn(1, up, 20);
	CHECK(volume() == 79);
	start("midiPan", 80);
	turn(2, down, 129);
	CHECK(pan() == 79);
	turn(2, down, 1290);
	CHECK(pan() == 69);
	start("midiPan", 80);
	turn(2, up, 64);
	CHECK(pan() == 80);
	turn(2, up, 1);
	CHECK(pan() == 81);
	run(client, "history.undo");
	turn(2, up, 64); // afresh from the value that undo put back
	CHECK(pan() == 80);

	// Afresh, too, after another client's change, on another track in its place and in another project.
	start("midiPan", 90);
	turn(2, up, 1);
	CHECK(pan() == 90);
	start("midiVolume", 80);
	turn(3, up, 64);
	run(client, "track.move", {{"track", other.track}, {"parent", 0}, {"index", 0}});
	turn(3, up, 1);
	CHECK(midiOf(client, other, "midiVolume") == 80);
	CHECK(volume() == 80);
	turn(3, up, 63);
	run(client, "project.new");
	addMidiTrack(client);
	const TestTrack last = addMidiTrack(client);
	REQUIRE(last.channel == other.channel);
	run(client, "channel.set", {{"channel", last.channel}, {"midiVolume", 80}});
	run(client, "track.move", {{"track", last.track}, {"parent", 0}, {"index", 0}});
	turn(3, up, 1);
	CHECK(midiOf(client, last, "midiVolume") == 80);
}

TEST_CASE("turns that change nothing leave the project unmodified and keep the movement going", "[unit]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	const TestTrack track = addMidiTrack(client);
	setup(client, Json::array({control("cc", 1, true, true, false, 16383)}),
		Json::array({parameterAssignment(track.position, "volume")}));
	const auto turn = [&](double time, int value, int count)
	{ inputAt(client, time, Json(static_cast<size_t>(count), message(0xB0, 0, 1, value))); };
	run(client, "channel.set", {{"channel", track.channel}, {"midiVolume", 127}});
	run(client, "project.save", {{"path", (dir.path() / "turns.dawproject").u8string()}});
	const Json saved = run(client, "project.revision");
	REQUIRE(saved.at("modified") == false);
	turn(100000.0, 1, 200); // against the end stop
	turn(200000.0, 0x41, 1);
	CHECK(run(client, "project.revision") == saved);

	// Slow turns reach a step every 800 ms, but there is no pause between them.
	const auto position = [&] { return run(client, "history.get").at("position").get<int>(); };
	const int before = position();
	for (int each = 0; each < 8; ++each)
		turn(300000.0 + (each * 400.0), 0x41, 60);
	CHECK(midiOf(client, track, "midiVolume") == 123);
	CHECK(position() == before + 1);
}

TEST_CASE("a button that toggles a pan goes right from the center, on audio and MIDI tracks", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	const TestTrack audio = addTrack(client);
	const TestTrack midi = addMidiTrack(client);
	setup(client, Json::array({control("noteOn", 1), control("noteOn", 2)}),
		Json::array({parameterAssignment(audio.position, "pan", true, true),
			parameterAssignment(midi.position, "pan", true, true)}));
	const Json press = Json::array({message(0x90, 0, 1, 127), message(0x90, 0, 2, 127)});
	input(client, press);
	CHECK(panOf(client, audio) == 1.0);
	CHECK(midiOf(client, midi, "midiPan") == 127); // an unset pan is the center, too
	input(client, press);
	CHECK(panOf(client, audio) == -1.0);
	CHECK(midiOf(client, midi, "midiPan") == 0);
	run(client, "channel.set", {{"channel", midi.channel}, {"midiPan", 64}});
	input(client, press);
	CHECK(midiOf(client, midi, "midiPan") == 127);
}

TEST_CASE("a light goes off when its control or assignment goes, and the others stay as they are", "[unit]")
{
	const gnubase::test::TempDir dir;
	Device device;
	Client& client = *device.client;
	run(client, "transport.set", {{"cycle", true}});
	run(client, "transport.toggle", {{"setting", "metronome"}});
	const Json assignments = Json::array({toggling("cycle"), toggling("metronome")});
	const Json first = transmitting(control("noteOn", 1));
	const Json second = transmitting(control("noteOn", 2));
	const auto light = [&]
	{
		run(client, "genericRemote.set", {{"output", ""}});
		device.sent();
		lights(client, assignments);
		REQUIRE(device.sent() == std::vector<Bytes>{{0x90, 1, 127}, {0x90, 2, 127}});
	};

	// An assignment's device set to none, alone and together with a change of the controls.
	light();
	setup(client, Json::array({first, second}), Json::array({nullptr, assignments.at(1)}));
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 1, 0}});
	light();
	Json renamed = second;
	renamed["name"] = "Click";
	setup(client, Json::array({first, renamed}), Json::array({nullptr, assignments.at(1)}));
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 1, 0}});

	// A control deleted, so that the next one takes its place in the table, and Transmit switched off.
	light();
	setup(client, Json::array({second}), Json::array({assignments.at(1)}));
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 1, 0}});
	light();
	setup(client, Json::array({first, control("noteOn", 2)}), assignments);
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 2, 0}});

	// The control gets another message, by hand or with Learn.
	light();
	setup(client, Json::array({first, transmitting(control("noteOn", 3))}), assignments);
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 2, 0}, {0x90, 3, 127}});
	light();
	run(client, "genericRemote.learn", {{"control", 1}});
	input(client, Json::array({message(0xB0, 0, 9, 1)}));
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 2, 0}, {0xB0, 9, 127}});

	// Import of another setup.
	setup(client, Json::array({control("cc", 5)}), Json::array({nullptr}));
	const std::string file = (dir.path() / "remote.xml").u8string();
	run(client, "genericRemote.export", {{"path", file}});
	light();
	run(client, "genericRemote.import", {{"path", file}});
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 1, 0}, {0x90, 2, 0}});

	// Another output port: the old one's lights go off.
	light();
	run(client, "genericRemote.set", {{"output", "dummy/out/Keys"}});
	CHECK(device.sent() == std::vector<Bytes>{{0x90, 1, 0}, {0x90, 2, 0}});
}

TEST_CASE("a changed setup turns the lights of buttons off and leaves faders where they are", "[unit]")
{
	Device device;
	Client& client = *device.client;
	const TestTrack track = addTrack(client);
	const Json assignments = Json::array({parameterAssignment(track.position, "volume"),
		parameterAssignment(track.position, "pan"), parameterAssignment(track.position, "mute", true, true)});
	run(client, "parameter.set", {{"channel", track.channel}, {"target", {{"type", "mute"}}}, {"value", 1.0}});
	const Json fader = control("cc", 1);
	const Json bend = control("pitchBend", 0, true, false, false, 16383);
	const Json button = control("noteOn", 3);
	const Json controls = Json::array({transmitting(fader), transmitting(bend), transmitting(button)});
	const auto show = [&]
	{
		run(client, "genericRemote.set", {{"output", ""}});
		setup(client, controls, assignments);
		device.sent();
		run(client, "genericRemote.set", {{"output", "dummy/out/Lights"}});
		REQUIRE(device.sent().size() == 3);
	};
	const std::vector<Bytes> dark = {{0x90, 3, 0}};

	// Transmit off, another output, and the controls gone.
	show();
	setup(client, Json::array({fader, bend, button}), assignments);
	CHECK(device.sent() == dark);
	show();
	run(client, "genericRemote.set", {{"output", "dummy/out/Keys"}});
	CHECK(device.sent() == dark);
	show();
	setup(client, Json::array(), Json::array());
	CHECK(device.sent() == dark);

	// A pitch bend has no address, so another one in the table changes nothing for the device.
	show();
	Json addressed = controls;
	addressed.at(1)["address"] = 5;
	setup(client, addressed, assignments);
	CHECK(device.sent().empty());
}
