// SPDX-License-Identifier: GPL-3.0-or-later
// The generic remote (#194, reference manual pp. 1091-1095, docs/features/generic-remote.md): genericRemote.setup and
// genericRemote.set keep a table of controls and banks of assignments, genericRemote.learn takes a control's message
// from the input, and genericRemote.remoteInput lets the messages that come in change channel parameters and run
// engine commands.
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "platform/hosttime.h"
#include "platform/midi/dummyport.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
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
			{"maxValue", maxValue}, {"receive", receive}, {"relative", relative}, {"pickup", pickup}};
	}

	Json parameterAssignment(const Json& channel, const std::string& type, bool pushButton = false, bool toggle = false)
	{
		return {{"target", {{"type", "parameter"}, {"channel", channel}, {"target", {{"type", type}}}}},
			{"pushButton", pushButton}, {"toggle", toggle}};
	}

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
