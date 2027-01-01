// SPDX-License-Identifier: GPL-3.0-or-later
// Controller surfaces (#193, reference manual pp. 1014-1048, docs/features/controller-surfaces.md): the scripts in the
// controllers folder define surfaces with controllerSurface.define, and what comes in on a surface's MIDI input changes
// parameters and runs commands by the mappings of its active page, which the device's output shows.
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "platform/hosttime.h"
#include "platform/midi/dummyport.h"
#include "scripting/controllerscripts.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Approx;
using Catch::Matchers::ContainsSubstring;

namespace
{
	const char* const g_surface = "Acme/Mini";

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

	// An audio track's channel; the tracks here are the mixer's channels from 0 on.
	ObjectId addChannel(Client& client)
	{
		return run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
	}

	double valueOf(Client& client, ObjectId channel, const std::string& type = "pan")
	{
		return run(client, "parameter.get", {{"channel", channel}, {"target", {{"type", type}}}})
			.at("parameter")
			.at("value")
			.get<double>();
	}

	void setPan(Client& client, ObjectId channel, double value)
	{
		run(client, "parameter.set", {{"channel", channel}, {"target", {{"type", "pan"}}}, {"value", value}});
	}

	Json control(const std::string& name, const std::string& type, const std::string& status, int number)
	{
		return {{"name", name}, {"type", type}, {"message", {{"status", status}, {"number", number}}}};
	}

	Json parameter(const Json& channel, const std::string& type = "pan")
	{
		return {{"target", {{"type", "parameter"}, {"channel", channel}, {"target", {{"type", type}}}}}};
	}

	// The surface Acme/Mini with these controls, and one page, Mix, with these mappings.
	Json surface(const std::vector<Json>& controls, const Json& mappings = Json::object())
	{
		return {{"vendor", "Acme"}, {"model", "Mini"}, {"controls", controls},
			{"pages", Json::array({Json{{"name", "Mix"}, {"mappings", mappings}}})}};
	}

	Json message(int status, int channel, int data1, int data2 = 0)
	{
		return {{"status", status}, {"channel", channel}, {"data1", data1}, {"data2", data2}};
	}

	Json cc(int number, int value)
	{
		return message(0xB0, 0, number, value);
	}

	void input(Client& client, const std::vector<Json>& events, double time = 0.0)
	{
		run(client, "controllerSurface.remoteInput", {{"surface", g_surface}, {"time", time}, {"events", events}});
	}

	Json map(Json mapping, const std::string& controlName)
	{
		mapping["surface"] = g_surface;
		mapping["control"] = controlName;
		return mapping;
	}

	// An engine with the dummy MIDI ports Mini In and Mini Out, and what it sent to Mini Out.
	struct Device
	{
		explicit Device(const std::filesystem::path& settings = {})
		{
			auto dummy = std::make_unique<gnubase::midi::DummyBackend>();
			backend = dummy.get();
			backend->addLoopback("Mini In");
			backend->addLoopback("Mini Out");
			std::vector<std::unique_ptr<gnubase::midi::Backend>> midi;
			midi.push_back(std::move(dummy));
			engine = std::make_unique<Engine>(gnubase::audio::makeBackends(), settings, std::move(midi));
			client = std::make_unique<Client>(*engine);
			listen();
		}

		void listen()
		{
			output = backend->openInput("Mini Out",
				[this](const gnubase::audio::MidiMessage& received, gnubase::HostTime /*time*/)
				{ messages.emplace_back(received.bytes.begin(), received.bytes.begin() + received.size); });
			keys = backend->openOutput("Mini In");
		}

		// Moves a control of the device, which the engine takes with the next block.
		void send(uint8_t status, uint8_t data1, uint8_t data2) const
		{
			gnubase::audio::MidiMessage sent;
			sent.size = 3;
			sent.bytes = {status, data1, data2};
			keys->send(sent, gnubase::hostTime() - 1000000000);
			run(*client, "audio.render", {{"frames", 64}});
		}

		// The messages since the last call. The command that sent them has answered, so they are all there.
		std::vector<std::vector<int>> shown() { return std::exchange(messages, {}); }

		gnubase::midi::DummyBackend* backend = nullptr;
		std::vector<std::vector<int>> messages; // written on the command thread, read once it has answered
		std::unique_ptr<Engine> engine;
		std::unique_ptr<Client> client;
		std::unique_ptr<gnubase::midi::Input> output;
		std::unique_ptr<gnubase::midi::Output> keys;
	};

	using Shown = std::vector<std::vector<int>>;

	void writeScript(const std::filesystem::path& settings, const std::string& name, const std::string& code)
	{
		std::filesystem::create_directories(settings / "controllers");
		std::ofstream(settings / "controllers" / name, std::ios::binary) << code;
	}

	// Waits until the controller scripts ran, whose last call announces that.
	Json scriptsRan(Client& client)
	{
		Json list = run(client, "controllerSurface.list");
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(1);
		while ((list.at("running").get<bool>() || list.at("scripts").empty()) &&
			std::chrono::steady_clock::now() < deadline)
		{
			client.wait(std::chrono::seconds(1));
			list = run(client, "controllerSurface.list");
		}
		REQUIRE(!list.at("running").get<bool>());
		return list;
	}
}

TEST_CASE("controllerSurface.define checks a surface and fills in what it leaves out", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	CHECK(run(client, "controllerSurface.list").at("surfaces").empty());

	const Json defined = run(client, "controllerSurface.define",
		{{"vendor", "Acme"}, {"model", "Mini"},
			{"controls",
				{control("Knob", "knob", "cc", 7),
					{{"name", "Wheel"}, {"type", "pitchbend"}, {"message", {{"status", "pitchBend"}}}},
					{{"name", "Logo"}, {"type", "panel"}}}}});
	CHECK(defined.at("surface") == g_surface);
	CHECK(defined.at("enabled") == true);
	CHECK(defined.at("connected") == false);
	CHECK(defined.at("input").is_null());
	CHECK(defined.at("page") == "Page 1");
	CHECK(defined.at("controls")[0].at("message") ==
		Json{{"status", "cc"}, {"channel", 0}, {"number", 7}, {"valueMode", "absolute"}, {"minimum", 0},
			{"maximum", 127}});
	CHECK(defined.at("controls")[1].at("message").at("maximum") == 16383);
	CHECK(run(client, "controllerSurface.list").at("surfaces") == Json::array({defined}));

	const auto refused = [&](const std::vector<Json>& controls, const Json& mappings = Json::object())
	{ return reject(client, "controllerSurface.define", surface(controls, mappings)); };
	const Json knob = control("Knob", "knob", "cc", 7);
	CHECK_THAT(refused({knob, knob}), ContainsSubstring("name"));
	CHECK_THAT(refused({control("Knob", "knob", "cc", 128)}), ContainsSubstring("at most 127"));
	CHECK_THAT(refused({control("Knob", "knob", "cc14", 32)}), ContainsSubstring("at most 31"));
	CHECK_THAT(refused({{{"name", "Knob"}, {"type", "knob"}, {"message", {{"status", "cc"}}}}}),
		ContainsSubstring("needs a number"));
	CHECK_THAT(refused({control("Logo", "panel", "cc", 1)}), ContainsSubstring("only drawn"));
	Json relativeNote = control("Pad", "pad", "note", 7);
	relativeNote["message"]["valueMode"] = "relativeSignedBit";
	CHECK_THAT(refused({relativeNote}), ContainsSubstring("only be relative as a cc"));
	Json wide = knob;
	wide["message"]["maximum"] = 128;
	CHECK_THAT(refused({wide}), ContainsSubstring("more than its message can have"));
	wide["message"]["maximum"] = 0;
	CHECK_THAT(refused({wide}), ContainsSubstring("below its maximum"));
	CHECK_THAT(refused({knob}, {{"Fader", parameter(0)}}), ContainsSubstring("no control Fader"));
	CHECK_THAT(
		refused({knob}, {{"Knob", {{"target", {{"type", "command"}}}}}}), ContainsSubstring("names its command"));
	CHECK_THAT(refused({knob}, {{"Knob", {{"target", {{"type", "page"}}}}}}), ContainsSubstring("a page or a step"));
	CHECK(run(client, "controllerSurface.list").at("surfaces") == Json::array({defined}));
	CHECK_THAT(reject(client, "controllerSurface.set", {{"surface", "Acme/Maxi"}, {"enabled", false}}),
		ContainsSubstring("no controller surface Acme/Maxi"));
}

TEST_CASE("the user's ports, pages and mappings of a controller surface are saved for its script's next run", "[unit]")
{
	const gnubase::test::TempDir dir;
	const Json definition =
		surface({control("Knob", "knob", "cc", 7), control("Fader", "fader", "cc", 8)}, {{"Knob", parameter(0)}});
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		run(client, "controllerSurface.define", definition);
		run(client, "controllerSurface.set", {{"surface", g_surface}, {"input", "dummy/in/Keys"}, {"enabled", false}});

		// The user's mapping is over the script's, which can't be removed and comes back.
		Json mapped = run(client, "controllerSurface.map", map(parameter(1, "volume"), "Knob"));
		const Json& knob = mapped.at("pages")[0].at("mappings").at("Knob");
		CHECK(knob.at("user") == true);
		CHECK(knob.at("target").at("channel") == 1);
		CHECK(knob.at("mode") == "jump");
		CHECK(knob.at("maximum") == 1.0);
		const Json unmap = {{"surface", g_surface}, {"control", "Knob"}};
		mapped = run(client, "controllerSurface.unmap", unmap);
		CHECK(mapped.at("pages")[0].at("mappings").at("Knob").at("user") == false);
		CHECK_THAT(reject(client, "controllerSurface.unmap", unmap), ContainsSubstring("no mapping of the user's"));
		run(client, "controllerSurface.map", map(parameter(2), "Fader"));

		// Only the user's own pages change.
		const auto page = [&](const std::string& command, Json parameters)
		{
			parameters["surface"] = g_surface;
			return std::make_pair("controllerSurface." + command, parameters);
		};
		const auto [add, copy] = page("addPage", {{"page", "Copy"}, {"copyOf", "Mix"}});
		const Json added = run(client, add, copy);
		REQUIRE(added.at("pages").size() == 2);
		CHECK(added.at("pages")[1].at("factory") == false);
		CHECK(added.at("pages")[1].at("mappings").at("Knob").at("user") == true);
		CHECK_THAT(reject(client, add, copy), ContainsSubstring("already"));
		for (const auto& [command, parameters] :
			{page("removePage", {{"page", "Mix"}}), page("renamePage", {{"page", "Mix"}, {"name", "Other"}})})
			CHECK_THAT(reject(client, command, parameters), ContainsSubstring("a page of the surface's script"));
		run(client, "controllerSurface.set", {{"surface", g_surface}, {"page", "Copy"}});
		const auto [rename, second] = page("renamePage", {{"page", "Copy"}, {"name", "Second"}});
		CHECK(run(client, rename, second).at("page") == "Second");
		const auto [addMore, third] = page("addPage", {{"page", "Third"}});
		run(client, addMore, third);
		const auto [remove, gone] = page("removePage", {{"page", "Third"}});
		CHECK(run(client, remove, gone).at("pages").size() == 2);
	}
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	CHECK(run(client, "controllerSurface.list").at("surfaces").empty());
	Json restored = run(client, "controllerSurface.define", definition);
	CHECK(restored.at("input") == "dummy/in/Keys");
	CHECK(restored.at("enabled") == false);
	CHECK(restored.at("page") == "Mix"); // the active page isn't saved
	REQUIRE(restored.at("pages").size() == 2);
	CHECK(restored.at("pages")[0].at("mappings").at("Fader").at("target").at("channel") == 2);
	CHECK(restored.at("pages")[1].at("name") == "Second");

	// A mapping of a control that the script no longer has waits for it.
	Json less = definition;
	less.at("controls").erase(1);
	restored = run(client, "controllerSurface.define", less);
	CHECK(!restored.at("pages")[0].at("mappings").contains("Fader"));
	restored = run(client, "controllerSurface.define", definition);
	CHECK(restored.at("pages")[0].at("mappings").contains("Fader"));
}

TEST_CASE("a mapping's mode and range say how a controller surface's control moves its parameter", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	const ObjectId channel = addChannel(client);
	run(client, "controllerSurface.define",
		surface({control("Knob", "knob", "cc", 7), control("Pad", "pad", "note", 36)}));
	const auto mapPan =
		[&](const std::string& mode, double minimum = 0.0, double maximum = 1.0, const std::string& name = "Knob")
	{
		Json mapping = map(parameter(0), name);
		mapping["mode"] = mode;
		mapping["minimum"] = minimum;
		mapping["maximum"] = maximum;
		run(client, "controllerSurface.map", mapping);
	};

	SECTION("jump")
	{
		mapPan("jump");
		input(client, {cc(7, 127)});
		CHECK(valueOf(client, channel) == Approx(1.0));
		input(client, {cc(8, 0)}); // another control's
		input(client, {message(0xB0, 1, 7, 0)});
		CHECK(valueOf(client, channel) == Approx(1.0));
		mapPan("jump", 0.5, 0.75); // of -1 to 1
		input(client, {cc(7, 127)});
		CHECK(valueOf(client, channel) == Approx(0.5));
		input(client, {cc(7, 0)});
		CHECK(valueOf(client, channel) == Approx(0.0));
		mapPan("jump", 1.0, 0.0); // turned around
		input(client, {cc(7, 127)});
		CHECK(valueOf(client, channel) == Approx(-1.0));
	}
	SECTION("pickup waits until the control reaches the value")
	{
		mapPan("pickup");
		input(client, {cc(7, 0), cc(7, 40)});
		CHECK(valueOf(client, channel) == Approx(0.0));
		input(client, {cc(7, 70)}); // passed the middle
		CHECK(valueOf(client, channel) == Approx((70.0 / 127.0 * 2.0) - 1.0));
		input(client, {cc(7, 20)}); // it follows now
		CHECK(valueOf(client, channel) == Approx((20.0 / 127.0 * 2.0) - 1.0));
		setPan(client, channel, 0.5); // changed elsewhere
		input(client, {cc(7, 30)});
		CHECK(valueOf(client, channel) == Approx(0.5));
	}
	SECTION("scaled moves the value and the control towards each other")
	{
		mapPan("scaled");
		input(client, {cc(7, 0)}); // where it is
		CHECK(valueOf(client, channel) == Approx(0.0));
		input(client, {cc(7, 32)}); // 32 of its 127 steps up take the value as far of its own way up
		CHECK(valueOf(client, channel) == Approx(32.0 / 127.0));
		input(client, {cc(7, 127)});
		CHECK(valueOf(client, channel) == Approx(1.0));
		input(client, {cc(7, 10)}); // they met at the end
		CHECK(valueOf(client, channel) == Approx((10.0 / 127.0 * 2.0) - 1.0));
	}
	SECTION("toggle switches with each press")
	{
		mapPan("toggle", 0.5, 1.0, "Pad");
		const std::vector<Json> press = {message(0x90, 0, 36, 1), message(0x80, 0, 36, 64)};
		input(client, press);
		CHECK(valueOf(client, channel) == Approx(1.0));
		input(client, press);
		CHECK(valueOf(client, channel) == Approx(0.0));
		// A knob presses when it comes into its upper half.
		mapPan("toggle", 0.5, 1.0);
		input(client, {cc(7, 10), cc(7, 70), cc(7, 80), cc(7, 127)});
		CHECK(valueOf(client, channel) == Approx(1.0));
	}
	SECTION("a button sets one value")
	{
		mapPan("jump", 0.75, 0.75, "Pad");
		input(client, {message(0x90, 0, 36, 1)});
		CHECK(valueOf(client, channel) == Approx(0.5));
	}
}

TEST_CASE("one movement of a controller surface is one undo step", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	const ObjectId channel = addChannel(client);
	run(client, "controllerSurface.define", surface({control("Knob", "knob", "cc", 7)}, {{"Knob", parameter(0)}}));
	input(client, {cc(7, 80)}, 1000.0);
	input(client, {cc(7, 90)}, 1100.0);
	input(client, {cc(7, 127)}, 3000.0);
	run(client, "history.undo");
	CHECK(valueOf(client, channel) == Approx((90.0 / 127.0 * 2.0) - 1.0));
	run(client, "history.undo");
	CHECK(valueOf(client, channel) == Approx(0.0));
	CHECK(run(client, "project.get").at("tracks").size() == 1);
}

TEST_CASE("the controls of a controller surface understand every message and relative mode", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	const ObjectId channel = addChannel(client);
	const auto define = [&](const Json& midi)
	{
		setPan(client, channel, 0.0);
		run(client, "controllerSurface.define",
			surface({{{"name", "Knob"}, {"type", "knob"}, {"message", midi}}}, {{"Knob", parameter(0)}}));
	};
	const auto share = [&] { return (valueOf(client, channel) + 1.0) / 2.0; };

	define({{"status", "cc14"}, {"number", 1}});
	input(client, {cc(1, 32), cc(33, 5)});
	CHECK(share() == Approx(((32 * 128) + 5) / 16383.0));
	define({{"status", "nrpn"}, {"number", 300}});
	input(client, {cc(99, 2), cc(98, 44), cc(6, 16), cc(38, 1)});
	CHECK(share() == Approx(((16 * 128) + 1) / 16383.0));
	input(client, {cc(101, 2), cc(100, 44), cc(6, 127)}); // an RPN of the same number
	CHECK(share() == Approx(((16 * 128) + 1) / 16383.0));
	define({{"status", "pitchBend"}, {"channel", 3}});
	input(client, {message(0xE0, 3, 0, 0)});
	define({{"status", "polyPressure"}, {"number", 60}});
	input(client, {message(0xA0, 0, 60, 127)});
	CHECK(share() == Approx(1.0));
	define({{"status", "channelPressure"}});
	input(client, {message(0xD0, 0, 127)});
	CHECK(share() == Approx(1.0));
	define({{"status", "cc"}, {"number", 7}, {"minimum", 20}, {"maximum", 120}});
	input(client, {cc(7, 120)});
	CHECK(share() == Approx(1.0));
	input(client, {cc(7, 5)});
	CHECK(share() == Approx(0.0));

	// Endless encoders (p. 1031): two steps to the right, then five to the left.
	struct Relative
	{
		const char* mode;
		int right;
		int left;
	};
	for (const Relative& relative : {Relative{"relativeSignedBit", 66, 5}, Relative{"relativeBinaryOffset", 66, 59},
			 Relative{"relativeTwosComplement", 2, 123}})
	{
		CAPTURE(relative.mode);
		define({{"status", "cc"}, {"number", 7}, {"valueMode", relative.mode}});
		input(client, {cc(7, relative.right)});
		CHECK(share() == Approx(0.5 + (2.0 / 127.0)));
		input(client, {cc(7, relative.left)});
		CHECK(share() == Approx(0.5 - (3.0 / 127.0)));
	}
}

TEST_CASE("a controller surface's button whose press comes in several messages presses once", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	const ObjectId channel = addChannel(client);
	Json mapping = parameter(0, "mute");
	mapping["mode"] = "toggle";
	struct Button
	{
		const char* status;
		int number;
		std::vector<Json> press;
		std::vector<Json> release;
	};
	const std::vector<Button> buttons = {
		{"nrpn", 300, {cc(99, 2), cc(98, 44), cc(6, 127), cc(38, 127)}, {cc(6, 0), cc(38, 0)}},
		{"cc14", 1, {cc(1, 127), cc(33, 127)}, {cc(1, 0), cc(33, 0)}},
		{"polyPressure", 60, {message(0xA0, 0, 60, 20), message(0xA0, 0, 60, 90)}, {message(0xA0, 0, 60, 0)}},
		{"channelPressure", 0, {message(0xD0, 0, 20), message(0xD0, 0, 90)}, {message(0xD0, 0, 0)}},
		{"pitchBend", 0, {message(0xE0, 0, 0, 64), message(0xE0, 0, 127, 127)}, {message(0xE0, 0, 0, 0)}},
	};
	for (const Button& button : buttons)
	{
		CAPTURE(button.status);
		Json midi = {{"status", button.status}};
		if (button.number != 0)
			midi["number"] = button.number;
		run(client, "controllerSurface.define",
			surface({{{"name", "Pad"}, {"type", "pad"}, {"message", midi}}}, {{"Pad", mapping}}));
		for (const double muted : {1.0, 0.0})
		{
			input(client, button.press);
			CHECK(valueOf(client, channel, "mute") == muted);
			input(client, button.release);
			CHECK(valueOf(client, channel, "mute") == muted);
		}
	}

	// A button that sends no release still presses each time.
	run(client, "controllerSurface.define", surface({control("Pad", "pad", "cc", 7)}, {{"Pad", mapping}}));
	input(client, {cc(7, 127)});
	CHECK(valueOf(client, channel, "mute") == 1.0);
	input(client, {cc(7, 127)});
	CHECK(valueOf(client, channel, "mute") == 0.0);
}

TEST_CASE("controls of a controller surface run commands and turn its mapping pages", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	const ObjectId first = addChannel(client);
	const ObjectId second = addChannel(client);
	const auto target = [](const Json& named) { return Json{{"target", named}}; };
	Json definition = surface(
		{control("Knob", "knob", "cc", 7), control("Next", "button", "cc", 20), control("Do", "button", "cc", 21)},
		{{"Knob", parameter(0)}, {"Next", target({{"type", "page"}, {"step", 1}})},
			{"Do",
				target({{"type", "command"}, {"command", "transport.set"}, {"parameters", {{"metronome", true}}}})}});
	definition.at("pages").push_back({{"name", "Two"},
		{"mappings",
			{{"Knob", parameter(1)}, {"Next", target({{"type", "page"}, {"page", "Mix"}})},
				{"Do", target({{"type", "command"}, {"command", "no.such"}})}}}});
	run(client, "controllerSurface.define", definition);

	REQUIRE(run(client, "transport.get").at("metronome") == false);
	input(client, {cc(21, 127), cc(21, 0)});
	CHECK(run(client, "transport.get").at("metronome") == true);

	// All in one batch: each message acts on the page that the ones before it turned to.
	input(client, {cc(7, 127), cc(20, 127), cc(20, 0), cc(7, 0)});
	CHECK(valueOf(client, first) == Approx(1.0));
	CHECK(valueOf(client, second) == Approx(-1.0));
	Json shown = run(client, "controllerSurface.list").at("surfaces")[0];
	CHECK(shown.at("page") == "Two");
	CHECK(shown.at("touched") == Json{{"control", "Knob"}, {"value", 0.0}});

	// A command that fails leaves the messages after it.
	while (client.poll())
	{
	}
	input(client, {cc(21, 127), cc(7, 127)});
	const std::optional<Json> failed = gnubase::test::waitForEvent(client, "controllerSurface.failed");
	CHECK(failed.value_or(Json::object()).value("control", "") == "Do");
	CHECK(failed.value_or(Json::object()).value("command", "") == "no.such");
	CHECK(valueOf(client, second) == Approx(1.0));
	input(client, {cc(20, 127)});
	shown = run(client, "controllerSurface.list").at("surfaces")[0];
	CHECK(shown.at("page") == "Mix");
	CHECK_THAT(reject(client, "controllerSurface.set", {{"surface", g_surface}, {"page", "Three"}}),
		ContainsSubstring("no mapping page Three"));

	// A command of the user interface goes to it.
	run(client, "controllerSurface.map", map(target({{"type", "uiCommand"}, {"command", "window.mixer"}}), "Do"));
	input(client, {cc(21, 127)});
	const std::optional<Json> ui = gnubase::test::waitForEvent(client, "controllerSurface.uiCommand");
	CHECK(ui.value_or(Json::object()).value("command", "") == "window.mixer");

	// The focused track, and nothing while there is none.
	run(client, "controllerSurface.map", map(parameter(nullptr), "Knob"));
	input(client, {cc(7, 0)});
	CHECK(valueOf(client, first) == Approx(1.0));
	run(client, "genericRemote.focus", {{"track", run(client, "project.get").at("tracks")[0].at("id")}});
	input(client, {cc(7, 0)});
	CHECK(valueOf(client, first) == Approx(-1.0));

	// A disabled surface doesn't act.
	run(client, "controllerSurface.set", {{"surface", g_surface}, {"enabled", false}});
	input(client, {cc(7, 127)});
	CHECK(valueOf(client, first) == Approx(-1.0));
}

TEST_CASE("controllerSurface.pick names the mapping target of a track's parameter", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	addChannel(client);
	run(client, "track.add", {{"type", "marker"}}); // has no channel, so it takes no position
	const ObjectId second = addChannel(client);
	const Json tracks = run(client, "project.get").at("tracks");
	ObjectId track = 0;
	for (const Json& each : tracks)
		if (each.value("channel", ObjectId{0}) == second)
			track = each.at("id").get<ObjectId>();
	while (client.poll())
	{
	}
	const Json picked = run(client, "controllerSurface.pick", {{"track", track}, {"target", {{"type", "pan"}}}});
	CHECK(picked.at("target") == parameter(1).at("target"));
	CHECK(picked.at("name") == "Pan");
	const std::optional<Json> event = gnubase::test::waitForEvent(client, "controllerSurface.picked");
	CHECK(event.value_or(Json()) == picked);

	// It is what controllerSurface.map takes.
	run(client, "controllerSurface.define", surface({control("Knob", "knob", "cc", 7)}));
	run(client, "controllerSurface.map", map({{"target", picked.at("target")}}, "Knob"));
	input(client, {cc(7, 127)});
	CHECK(valueOf(client, second) == Approx(1.0));

	CHECK_THAT(reject(client, "controllerSurface.pick", {{"track", 9999}, {"target", {{"type", "pan"}}}}),
		ContainsSubstring("no track 9999"));
	reject(client, "controllerSurface.pick",
		{{"track", track}, {"target", {{"type", "plugin"}, {"slot", 9999}, {"parameter", 0}}}});
}

TEST_CASE("a controller surface finds its MIDI ports, takes their messages and shows its values", "[integration]")
{
	Device device;
	Client& client = *device.client;
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const ObjectId channel = addChannel(client);
	const ObjectId other = addChannel(client);
	run(client, "midi.setPort", {{"id", "Mini In"}, {"input", true}, {"visible", false}}); // opened all the same

	Json quiet = control("Quiet", "knob", "cc", 9);
	quiet["transmit"] = false;
	Json definition =
		surface({control("Knob", "knob", "cc", 7), control("Mute", "button", "note", 36), quiet,
					control("Free", "knob", "cc", 10),
					{{"name", "Fader"}, {"type", "fader"}, {"message", {{"status", "pitchBend"}, {"channel", 2}}}}},
			{{"Knob", parameter(0)}, {"Mute", parameter(0, "mute")}, {"Quiet", parameter(0)}, {"Fader", parameter(1)}});
	definition["pages"][0]["mappings"]["Mute"]["mode"] = "toggle";
	definition["pages"].push_back({{"name", "Empty"}});
	definition["detect"] = {{"input", "Mini In"}, {"output", "Mini Out"}};
	const Json defined = run(client, "controllerSurface.define", definition);
	CHECK(defined.at("inputPort") == "dummy/in/Mini In");
	CHECK(defined.at("outputPort") == "dummy/out/Mini Out");
	CHECK(defined.at("connected") == true);
	CHECK(device.shown() == Shown{{0xB0, 7, 64}, {0x90, 36, 0}, {0xE2, 0, 64}});

	// What the device sent itself doesn't come back, but the light of a button that toggles does.
	device.send(0xB0, 7, 127);
	CHECK(valueOf(client, channel) == Approx(1.0));
	CHECK(device.shown().empty());
	device.send(0x90, 36, 127);
	device.send(0x80, 36, 0);
	CHECK(valueOf(client, channel, "mute") == 1.0);
	CHECK(device.shown() == Shown{{0x90, 36, 127}});
	device.send(0xB0, 10, 99); // a control without a mapping stays as it is
	CHECK(device.shown().empty());
	device.send(0xE2, 0, 0);
	CHECK(valueOf(client, other) == Approx(-1.0));
	setPan(client, channel, -1.0);
	CHECK(device.shown() == Shown{{0xB0, 7, 0}});
	run(client, "history.undo");
	CHECK(device.shown() == Shown{{0xB0, 7, 127}});

	// The lights of a page without the mappings go out, and come back with it.
	run(client, "controllerSurface.set", {{"surface", g_surface}, {"page", "Empty"}});
	CHECK(device.shown() == Shown{{0xB0, 7, 0}, {0x90, 36, 0}});
	run(client, "controllerSurface.set", {{"surface", g_surface}, {"page", "Mix"}});
	CHECK(device.shown() == Shown{{0xB0, 7, 127}, {0x90, 36, 127}});

	// Unplugged and back, it finds its ports again and gets everything.
	device.output.reset();
	device.keys.reset();
	device.backend->removeLoopback("Mini In");
	device.backend->removeLoopback("Mini Out");
	run(client, "midi.refresh");
	CHECK(run(client, "controllerSurface.list").at("surfaces")[0].at("connected") == false);
	gnubase::test::whileCommandsHeld(*device.engine,
		[&]
		{
			device.backend->addLoopback("Mini In");
			device.backend->addLoopback("Mini Out");
			device.listen();
		});
	run(client, "midi.refresh");
	CHECK(device.shown().size() == 3);
	device.send(0xB0, 7, 0);
	CHECK(valueOf(client, channel) == Approx(-1.0));

	// The user's choice of no input counts more than what the script looks for.
	run(client, "controllerSurface.set", {{"surface", g_surface}, {"input", ""}});
	device.send(0xB0, 7, 127);
	CHECK(valueOf(client, channel) == Approx(-1.0));
}

TEST_CASE("the scripts in the controllers folder define the controller surfaces", "[integration]")
{
	const gnubase::test::TempDir dir;
	writeScript(dir.path(), "a mini.lua", R"(
		local surface = {
			vendor = "Acme", model = "Mini", creator = "Test",
			detect = {input = "Mini In", output = "Mini Out"},
			controls = {},
			pages = {{name = "Pan", mappings = {}}},
		}
		for i = 1, 8 do
			local name = "Knob " .. i
			surface.controls[i] = {name = name, type = "knob", x = i, message = {status = "cc", number = 20 + i}}
			surface.pages[1].mappings[name] =
				{target = {type = "parameter", channel = i - 1, target = {type = "pan"}}, mode = "pickup"}
		end
		gnubase.controllerSurface.define(surface)
		print("defined", #surface.controls)
	)");
	writeScript(dir.path(), "b same.lua", R"(
		gnubase.controllerSurface.define{vendor = "Acme", model = "Mini", controls = {}}
	)");
	writeScript(dir.path(), "c sandbox.lua", "print(io, os, require)\nerror('stop')");
	writeScript(dir.path(), "notes.txt", "not a script");
	Device device(dir.path());
	Client& client = *device.client;
	const gnubase::scripting::ControllerScripts scripts(*device.engine);

	const Json list = scriptsRan(client);
	REQUIRE(list.at("scripts").size() == 3);
	CHECK(list.at("scripts")[0].at("name") == "a mini");
	CHECK(list.at("scripts")[0].at("error") == "");
	CHECK(list.at("scripts")[0].at("output") == "defined\t8\n");
	CHECK_THAT(list.at("scripts")[1].at("error").get<std::string>(),
		ContainsSubstring("Acme/Mini is already defined by a mini"));
	CHECK(list.at("scripts")[2].at("output") == "nil\tnil\tnil\n");
	CHECK_THAT(list.at("scripts")[2].at("error").get<std::string>(), ContainsSubstring("c sandbox.lua:2: stop"));
	REQUIRE(list.at("surfaces").size() == 1);
	const Json& mini = list.at("surfaces")[0];
	CHECK(mini.at("script") == "a mini");
	CHECK(mini.at("creator") == "Test");
	CHECK(mini.at("controls").size() == 8);
	CHECK(mini.at("connected") == true);
	CHECK(mini.at("pages")[0].at("mappings").at("Knob 8").at("target").at("channel") == 7);

	// Reload Scripts: what a changed script defines replaces its surface, and the surface of one that is gone goes.
	std::filesystem::remove(dir.path() / "controllers" / "a mini.lua");
	std::filesystem::remove(dir.path() / "controllers" / "c sandbox.lua");
	run(client, "controllerSurface.define", {{"vendor", "Acme"}, {"model", "By hand"}, {"controls", Json::array()}});
	run(client, "controllerSurface.reload");
	Json reloaded = scriptsRan(client);
	while (reloaded.at("scripts").size() != 1)
	{
		REQUIRE(gnubase::test::waitForEvent(client, "controllerSurface.changed"));
		reloaded = scriptsRan(client);
	}
	CHECK(reloaded.at("scripts")[0].at("error") == "");
	REQUIRE(reloaded.at("surfaces").size() == 2);
	CHECK(reloaded.at("surfaces")[0].at("script") == "b same");
	CHECK(reloaded.at("surfaces")[1].at("model") == "By hand");
}

TEST_CASE("the surface editor makes controller surfaces, edits their controls and undoes it", "[unit]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	const Json created = run(client, "controllerSurface.create",
		{{"vendor", "Acme"}, {"model", "Editor"}, {"creator", "Me"}, {"input", "dummy/in/Keys"}});
	CHECK(created.at("surface") == "Acme/Editor");
	CHECK(created.at("editor") == true);
	CHECK(created.at("script") == "Acme Editor");
	CHECK(created.at("input") == "dummy/in/Keys");
	CHECK(created.at("controls").empty());
	CHECK(created.at("canUndo") == false);
	CHECK(created.at("learn").is_null());
	const std::filesystem::path script = dir.path() / "controllers" / "Acme Editor.lua";
	REQUIRE(std::filesystem::exists(script));
	CHECK_THAT(gnubase::test::readText(script), ContainsSubstring("gnubase.controllerSurface.define"));
	CHECK_THAT(reject(client, "controllerSurface.create", {{"vendor", "Acme"}, {"model", "Editor"}}),
		ContainsSubstring("already"));
	CHECK_THAT(reject(client, "controllerSurface.create", {{"vendor", "Acme!"}, {"model", "Other"}}),
		ContainsSubstring("special characters"));

	// A knob is added manually, placed on the surface, and its place and message change.
	Json knob = control("Knob", "knob", "cc", 7);
	knob["x"] = 1.0;
	knob["y"] = 2.0;
	knob["width"] = 1.0;
	knob["height"] = 2.0;
	Json added = run(client, "controllerSurface.addControl", {{"surface", "Acme/Editor"}, {"control", knob}});
	REQUIRE(added.at("controls").size() == 1);
	CHECK(added.at("controls")[0].at("x") == 1.0);
	CHECK(added.at("controls")[0].at("shape") == "rectangular");
	CHECK(added.at("canUndo") == true);
	CHECK_THAT(gnubase::test::readText(script), ContainsSubstring("Knob"));
	CHECK_THAT(reject(client, "controllerSurface.addControl", {{"surface", "Acme/Editor"}, {"control", knob}}),
		ContainsSubstring("already"));
	const Json changes = {{"x", 3.0}, {"transmit", false},
		{"message",
			{{"status", "cc"}, {"channel", 2}, {"number", 8}, {"valueMode", "absolute"}, {"minimum", 0},
				{"maximum", 127}}}};
	Json updated = run(client, "controllerSurface.updateControl",
		{{"surface", "Acme/Editor"}, {"control", "Knob"}, {"changes", changes}});
	CHECK(updated.at("controls")[0].at("x") == 3.0);
	CHECK(updated.at("controls")[0].at("transmit") == false);
	CHECK(updated.at("controls")[0].at("message").at("number") == 8);
	CHECK(updated.at("controls")[0].at("message").at("channel") == 2);

	// Piano keys have a key range, and the first key can't be past the last.
	Json keys = {{"name", "Keys"}, {"type", "keys"}, {"firstKey", 36}, {"lastKey", 60}};
	added = run(client, "controllerSurface.addControl", {{"surface", "Acme/Editor"}, {"control", keys}});
	REQUIRE(added.at("controls").size() == 2);
	CHECK(added.at("controls")[1].at("firstKey") == 36);
	CHECK(added.at("controls")[1].at("lastKey") == 60);
	keys["name"] = "Backwards";
	keys["firstKey"] = 60;
	keys["lastKey"] = 36;
	CHECK_THAT(reject(client, "controllerSurface.addControl", {{"surface", "Acme/Editor"}, {"control", keys}}),
		ContainsSubstring("first key"));

	// A mapping of the user waits while its control is gone and comes back with it.
	run(client, "controllerSurface.map",
		{{"surface", "Acme/Editor"}, {"control", "Knob"},
			{"target", {{"type", "command"}, {"command", "transport.play"}}}});
	Json removed = run(client, "controllerSurface.removeControl", {{"surface", "Acme/Editor"}, {"control", "Knob"}});
	REQUIRE(removed.at("controls").size() == 1);
	CHECK(removed.at("pages")[0].at("mappings").empty());
	Json restored = run(client, "controllerSurface.undo", {{"surface", "Acme/Editor"}});
	REQUIRE(restored.at("controls").size() == 2);
	CHECK(restored.at("pages")[0].at("mappings").at("Knob").at("user") == true);

	// Undo goes back through the changes, and redo forward again.
	CHECK(run(client, "controllerSurface.undo", {{"surface", "Acme/Editor"}}).at("controls").size() == 1);
	CHECK(run(client, "controllerSurface.undo", {{"surface", "Acme/Editor"}}).at("controls").size() == 1);
	Json undone = run(client, "controllerSurface.undo", {{"surface", "Acme/Editor"}});
	CHECK(undone.at("controls").empty());
	CHECK(undone.at("canUndo") == false);
	CHECK(undone.at("canRedo") == true);
	CHECK_THAT(
		reject(client, "controllerSurface.undo", {{"surface", "Acme/Editor"}}), ContainsSubstring("nothing to undo"));
	CHECK(run(client, "controllerSurface.redo", {{"surface", "Acme/Editor"}}).at("controls").size() == 1);
	CHECK(run(client, "controllerSurface.redo", {{"surface", "Acme/Editor"}}).at("controls").size() == 1);
	Json redone = run(client, "controllerSurface.redo", {{"surface", "Acme/Editor"}});
	CHECK(redone.at("controls").size() == 2);
	CHECK(redone.at("canRedo") == true);
	redone = run(client, "controllerSurface.redo", {{"surface", "Acme/Editor"}});
	CHECK(redone.at("controls").size() == 1); // Knob was removed again
	CHECK(redone.at("canRedo") == false);
	CHECK_THAT(
		reject(client, "controllerSurface.redo", {{"surface", "Acme/Editor"}}), ContainsSubstring("nothing to redo"));

	// The editor's surface is a script, which runs again on the next start with the controls it has.
	CHECK_THAT(gnubase::test::readText(script), ContainsSubstring("Keys"));
	// A surface from a script is not the editor's to change.
	run(client, "controllerSurface.define", surface({control("Value", "knob", "cc", 1)}));
	CHECK_THAT(reject(client, "controllerSurface.addControl",
				   {{"surface", g_surface}, {"control", control("Another", "knob", "cc", 2)}}),
		ContainsSubstring("surface editor"));

	// Removing the surface takes its script and its saved settings with it.
	CHECK(run(client, "controllerSurface.remove", {{"surface", "Acme/Editor"}}).is_object());
	CHECK(run(client, "controllerSurface.list").at("surfaces").size() == 1);
	CHECK(!std::filesystem::exists(script));
	CHECK_THAT(reject(client, "controllerSurface.remove", {{"surface", "Acme/Editor"}}),
		ContainsSubstring("no controller surface"));
	const Json again = run(client, "controllerSurface.create", {{"vendor", "Acme"}, {"model", "Editor"}});
	CHECK(again.at("input").is_null());
	CHECK(again.at("controls").empty());
	CHECK(again.at("canUndo") == false);
}

TEST_CASE("the surface editor learns a control's message from the surface's input", "[unit]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	run(client, "controllerSurface.create", {{"vendor", "Acme"}, {"model", "Learn"}});
	const auto input = [&client](const std::vector<Json>& messages)
	{
		Json events = Json::array();
		for (const Json& message : messages)
			events.push_back(message);
		return run(client, "controllerSurface.remoteInput", {{"surface", "Acme/Learn"}, {"events", events}});
	};
	run(client, "controllerSurface.addControl",
		{{"surface", "Acme/Learn"}, {"control", {{"name", "Knob"}, {"type", "knob"}, {"x", 0.0}, {"y", 0.0}}}});
	Json state = run(client, "controllerSurface.list").at("surfaces")[0];
	REQUIRE(state.at("controls").size() == 1);
	CHECK(!state.at("controls")[0].contains("message"));

	// A note-off is no message to learn; the next controller message is.
	CHECK(
		run(client, "controllerSurface.learn", {{"surface", "Acme/Learn"}, {"control", "Knob"}}).at("learn") == "Knob");
	input({message(0x80, 3, 40, 0)});
	CHECK(run(client, "controllerSurface.list").at("surfaces")[0].at("learn") == "Knob");
	input({message(0xB0, 3, 21, 5)});
	state = run(client, "controllerSurface.list").at("surfaces")[0];
	CHECK(state.at("learn").is_null());
	CHECK(state.at("controls")[0].at("message") ==
		Json{{"status", "cc"}, {"channel", 3}, {"number", 21}, {"valueMode", "absolute"}, {"minimum", 0},
			{"maximum", 127}});
	CHECK(!run(client, "controllerSurface.undo", {{"surface", "Acme/Learn"}}).at("controls")[0].contains("message"));

	// MIDI Learn in Placement Mode adds the control that the message came for.
	CHECK(run(client, "controllerSurface.learn",
			  {{"surface", "Acme/Learn"}, {"control", "Mute"}, {"type", "button"}, {"x", 1.0}, {"y", 0.0},
				  {"width", 1.0}, {"height", 1.0}})
			  .at("learn") == "Mute");
	CHECK(run(client, "controllerSurface.list").at("surfaces")[0].at("controls").size() == 1);
	input({message(0x90, 5, 36, 100)});
	state = run(client, "controllerSurface.list").at("surfaces")[0];
	REQUIRE(state.at("controls").size() == 2);
	CHECK(state.at("controls")[1].at("name") == "Mute");
	CHECK(state.at("controls")[1].at("x") == 1.0);
	CHECK(state.at("controls")[1].at("message") ==
		Json{{"status", "note"}, {"channel", 5}, {"number", 36}, {"valueMode", "absolute"}, {"minimum", 0},
			{"maximum", 127}});

	// A pitch bend is 14 bits wide.
	run(client, "controllerSurface.learn", {{"surface", "Acme/Learn"}, {"control", "Knob"}});
	input({message(0xE0, 0, 0, 64)});
	state = run(client, "controllerSurface.list").at("surfaces")[0];
	CHECK(state.at("controls")[0].at("message").at("status") == "pitchBend");
	CHECK(state.at("controls")[0].at("message").at("maximum") == 16383);

	// A control that is only drawn can't learn a message, and a learn is cancelled without a control.
	run(client, "controllerSurface.addControl",
		{{"surface", "Acme/Learn"}, {"control", {{"name", "Keys"}, {"type", "keys"}}}});
	CHECK_THAT(reject(client, "controllerSurface.learn", {{"surface", "Acme/Learn"}, {"control", "Keys"}}),
		ContainsSubstring("only drawn"));
	run(client, "controllerSurface.learn", {{"surface", "Acme/Learn"}, {"control", "Knob"}});
	CHECK(run(client, "controllerSurface.learn", {{"surface", "Acme/Learn"}}).at("learn").is_null());
}

TEST_CASE("controller scripts can be imported, exported and deleted", "[unit]")
{
	const gnubase::test::TempDir dir;
	const gnubase::test::TempDir outside;
	const std::filesystem::path source = outside.path() / "Acme Pad.lua";
	std::ofstream(source, std::ios::binary)
		<< "gnubase.controllerSurface.define{vendor = \"Acme\", model = \"Pad\", controls = {}}\n";
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	const Json imported = run(client, "controllerSurface.importScript", {{"path", source.u8string()}});
	CHECK(imported.at("script") == "Acme Pad");
	const std::filesystem::path importedFile = dir.path() / "controllers" / "Acme Pad.lua";
	REQUIRE(std::filesystem::exists(importedFile));
	CHECK(gnubase::test::readText(importedFile) == gnubase::test::readText(source));
	CHECK_THAT(
		reject(client, "controllerSurface.importScript", {{"path", source.u8string()}}), ContainsSubstring("already"));
	CHECK_THAT(
		reject(client, "controllerSurface.importScript", {{"path", (outside.path() / "missing.lua").u8string()}}),
		ContainsSubstring("read"));

	const std::filesystem::path exported = outside.path() / "Copy.lua";
	run(client, "controllerSurface.exportScript", {{"script", "Acme Pad"}, {"path", exported.u8string()}});
	CHECK(gnubase::test::readText(exported) == gnubase::test::readText(source));
	CHECK_THAT(reject(client, "controllerSurface.exportScript", {{"script", "None"}, {"path", exported.u8string()}}),
		ContainsSubstring("no controller script"));

	// Deleting the script removes its surfaces and their saved settings.
	const Json definition = {{"vendor", "Acme"}, {"model", "Pad"}, {"script", "Acme Pad"}, {"controls", Json::array()}};
	run(client, "controllerSurface.define", definition);
	run(client, "controllerSurface.set", {{"surface", "Acme/Pad"}, {"input", "dummy/in/Keys"}});
	CHECK(run(client, "controllerSurface.list").at("surfaces").size() == 1);
	run(client, "controllerSurface.deleteScript", {{"script", "Acme Pad"}});
	CHECK(!std::filesystem::exists(importedFile));
	CHECK(run(client, "controllerSurface.list").at("surfaces").empty());
	CHECK_THAT(reject(client, "controllerSurface.deleteScript", {{"script", "Acme Pad"}}),
		ContainsSubstring("no controller script"));
	CHECK(run(client, "controllerSurface.define", definition).at("input").is_null());
}

TEST_CASE("controllerSurface.addControl adds several controls in one undo step", "[unit]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	run(client, "controllerSurface.create", {{"vendor", "Acme"}, {"model", "Multi"}});
	const Json first = {{"name", "X"}, {"type", "knob"}, {"x", 0.0}, {"y", 1.0}, {"width", 2.0}, {"height", 1.0},
		{"message", {{"status", "cc"}, {"number", 10}}}};
	const Json second = {{"name", "Y"}, {"type", "knob"}, {"x", 2.0}, {"y", 1.0}, {"width", 2.0}, {"height", 1.0},
		{"message", {{"status", "cc"}, {"number", 11}}}};
	const Json added = run(client, "controllerSurface.addControl",
		{{"surface", "Acme/Multi"}, {"controls", Json::array({first, second})}});
	REQUIRE(added.at("controls").size() == 2);
	CHECK(added.at("controls")[0].at("name") == "X");
	CHECK(added.at("controls")[1].at("name") == "Y");
	CHECK(added.at("canUndo") == true);
	const Json undone = run(client, "controllerSurface.undo", {{"surface", "Acme/Multi"}});
	CHECK(undone.at("controls").empty());
	CHECK(undone.at("canUndo") == false);
	CHECK(undone.at("canRedo") == true);
	CHECK(run(client, "controllerSurface.redo", {{"surface", "Acme/Multi"}}).at("controls").size() == 2);
	// Duplicates in the same call are refused, as is an empty list.
	CHECK_THAT(reject(client, "controllerSurface.addControl",
				   {{"surface", "Acme/Multi"}, {"controls", Json::array({first, first})}}),
		ContainsSubstring("already"));
	CHECK_THAT(reject(client, "controllerSurface.addControl", {{"surface", "Acme/Multi"}, {"controls", Json::array()}}),
		ContainsSubstring("at least one control"));
	CHECK(run(client, "controllerSurface.list").at("surfaces")[0].at("controls").size() == 2);
}

TEST_CASE("the surface editor's surface keeps its history and learn when the scripts run again", "[integration]")
{
	const gnubase::test::TempDir dir;
	Device device(dir.path());
	Client& client = *device.client;
	auto runs = std::make_shared<std::atomic<int>>(0);
	device.engine->setCommandRanHook(
		[runs](const std::string& command)
		{
			if (command == "controllerSurface.setScripts")
				++*runs;
		});
	const gnubase::scripting::ControllerScripts scripts(*device.engine);
	const auto initialDeadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
	while (*runs < 2 && std::chrono::steady_clock::now() < initialDeadline)
		client.wait(std::chrono::milliseconds(10));
	REQUIRE(*runs >= 2);
	run(client, "controllerSurface.create", {{"vendor", "Acme"}, {"model", "History"}, {"creator", "Me"}});
	// Creating the surface lists its script without running the scripts again.
	Json list = run(client, "controllerSurface.list");
	CHECK(*runs == 2);
	REQUIRE(list.at("scripts").size() == 1);
	CHECK(list.at("scripts")[0].at("name") == "Acme History");
	CHECK(list.at("scripts")[0].at("error") == "");
	Json knob = control("Knob", "knob", "cc", 7);
	knob["x"] = 1.0;
	knob["y"] = 2.0;
	run(client, "controllerSurface.addControl", {{"surface", "Acme/History"}, {"control", knob}});
	knob["name"] = "Knob 2";
	run(client, "controllerSurface.addControl", {{"surface", "Acme/History"}, {"control", knob}});
	const Json undone = run(client, "controllerSurface.undo", {{"surface", "Acme/History"}});
	CHECK(undone.at("controls").size() == 1);
	CHECK(undone.at("canUndo") == true);
	CHECK(undone.at("canRedo") == true);
	run(client, "controllerSurface.learn", {{"surface", "Acme/History"}, {"control", "Knob"}});
	runs->store(0);
	run(client, "controllerSurface.reload");
	const auto reloadDeadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
	while (*runs < 2 && std::chrono::steady_clock::now() < reloadDeadline)
		client.wait(std::chrono::milliseconds(10));
	REQUIRE(*runs >= 2);
	device.engine->setCommandRanHook({});
	list = run(client, "controllerSurface.list");
	REQUIRE(list.at("surfaces").size() == 1);
	const Json& after = list.at("surfaces")[0];
	CHECK(after.at("controls").size() == 1);
	CHECK(after.at("canUndo") == true);
	CHECK(after.at("canRedo") == true);
	CHECK(after.at("learn") == "Knob");
	CHECK(list.at("scripts")[0].at("error") == "");
	// Removing the surface takes its script from the list, also without running the scripts.
	run(client, "controllerSurface.remove", {{"surface", "Acme/History"}});
	list = run(client, "controllerSurface.list");
	CHECK(list.at("scripts").empty());
	CHECK(*runs == 2);
}

TEST_CASE("a reload does not overwrite a surface edited since the scripts began to run", "[integration]")
{
	const gnubase::test::TempDir dir;
	Device device(dir.path());
	Client& client = *device.client;
	auto runs = std::make_shared<std::atomic<int>>(0);
	auto ready = std::make_shared<std::atomic<bool>>(false);
	device.engine->setCommandRanHook(
		[runs, ready](const std::string& command)
		{
			if (command == "controllerSurface.setScripts")
				++*runs;
			if (command == "transport.get")
				ready->store(true);
		});
	const gnubase::scripting::ControllerScripts scripts(*device.engine);
	const auto initialDeadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
	while (*runs < 2 && std::chrono::steady_clock::now() < initialDeadline)
		client.wait(std::chrono::milliseconds(10));
	REQUIRE(*runs >= 2);
	run(client, "controllerSurface.create", {{"vendor", "Acme"}, {"model", "Race"}});
	const std::filesystem::path file = dir.path() / "controllers" / "Acme Race.lua";
	std::ofstream(file, std::ios::binary)
		<< "gnubase.transport.get{}\ngnubase.waitFor(\"test.continue\", 10)\n"
		   "gnubase.controllerSurface.define{vendor = \"Acme\", model = \"Race\", controls = {}}\n";
	runs->store(0);
	run(client, "controllerSurface.reload");
	const auto deadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
	while (!ready->load() && std::chrono::steady_clock::now() < deadline)
		client.wait(std::chrono::milliseconds(10));
	REQUIRE(ready->load());
	// The edit comes after the script was read and before its define arrives.
	Json knob = control("Knob", "knob", "cc", 7);
	knob["x"] = 3.0;
	knob["y"] = 4.0;
	run(client, "controllerSurface.addControl", {{"surface", "Acme/Race"}, {"control", knob}});
	device.engine->broadcast("test.continue");
	const auto finishDeadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
	while (*runs < 2 && std::chrono::steady_clock::now() < finishDeadline)
		client.wait(std::chrono::milliseconds(10));
	REQUIRE(*runs >= 2);
	device.engine->setCommandRanHook({});
	const Json list = run(client, "controllerSurface.list");
	REQUIRE(list.at("surfaces").size() == 1);
	const Json& after = list.at("surfaces")[0];
	REQUIRE(after.at("controls").size() == 1);
	CHECK(after.at("controls")[0].at("name") == "Knob");
	CHECK(after.at("controls")[0].at("x") == 3.0);
	CHECK(after.at("controls")[0].at("y") == 4.0);
	CHECK_THAT(gnubase::test::readText(file), ContainsSubstring("Knob"));
	CHECK_THAT(gnubase::test::readText(file), ContainsSubstring("number"));
}

TEST_CASE("an edit whose script can't be saved changes nothing", "[unit]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	run(client, "controllerSurface.create", {{"vendor", "Acme"}, {"model", "ReadOnly"}});
	Json knob = control("Knob", "knob", "cc", 7);
	knob["x"] = 1.0;
	run(client, "controllerSurface.addControl", {{"surface", "Acme/ReadOnly"}, {"control", knob}});
	const Json before = run(client, "controllerSurface.list").at("surfaces")[0];
	const std::filesystem::path file = dir.path() / "controllers" / "Acme ReadOnly.lua";
	std::filesystem::remove(file);
	std::filesystem::create_directory(file);
	CHECK_THAT(reject(client, "controllerSurface.updateControl",
				   {{"surface", "Acme/ReadOnly"}, {"control", "Knob"}, {"changes", {{"x", 5.0}}}}),
		ContainsSubstring("can't save"));
	Json after = run(client, "controllerSurface.list").at("surfaces")[0];
	CHECK(after.at("controls") == before.at("controls"));
	CHECK(after.at("canUndo") == before.at("canUndo"));
	CHECK(after.at("canRedo") == before.at("canRedo"));
	// A learned message that can't be saved leaves the control and the learn request as they were.
	run(client, "controllerSurface.learn", {{"surface", "Acme/ReadOnly"}, {"control", "Knob"}});
	const Result learned = client.call("controllerSurface.remoteInput",
		{{"surface", "Acme/ReadOnly"}, {"events", Json::array({message(0xB0, 2, 33, 10)})}});
	CHECK(!learned.ok());
	after = run(client, "controllerSurface.list").at("surfaces")[0];
	CHECK(after.at("controls") == before.at("controls"));
	CHECK(after.at("learn") == "Knob");
}

TEST_CASE("a surface written by the editor runs again as it was made", "[integration]")
{
	const gnubase::test::TempDir dir;
	Json before;
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		run(client, "controllerSurface.create", {{"vendor", "Acme"}, {"model", "Restart"}, {"creator", "Me"}});
		Json knob = control("Knob", "knob", "cc", 7);
		knob["x"] = 2.0;
		knob["y"] = 3.0;
		knob["width"] = 2.0;
		knob["height"] = 1.0;
		run(client, "controllerSurface.addControl", {{"surface", "Acme/Restart"}, {"control", knob}});
		run(client, "controllerSurface.updateControl",
			{{"surface", "Acme/Restart"}, {"control", "Knob"},
				{"changes",
					{{"message",
						{{"status", "cc"}, {"channel", 5}, {"number", 12}, {"valueMode", "absolute"}, {"minimum", 10},
							{"maximum", 100}}}}}});
		Json keys = {{"name", "Keys"}, {"type", "keys"}, {"x", 4.0}, {"y", 0.0}, {"width", 6.0}, {"height", 1.0},
			{"firstKey", 36}, {"lastKey", 60}};
		run(client, "controllerSurface.addControl", {{"surface", "Acme/Restart"}, {"control", keys}});
		run(client, "controllerSurface.map",
			{{"surface", "Acme/Restart"}, {"control", "Knob"},
				{"target", {{"type", "command"}, {"command", "transport.play"}}}});
		before = run(client, "controllerSurface.list").at("surfaces")[0];
	}
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		const gnubase::scripting::ControllerScripts scripts(engine);
		const Json list = scriptsRan(client);
		REQUIRE(list.at("surfaces").size() == 1);
		const Json& after = list.at("surfaces")[0];
		CHECK(after.at("surface") == "Acme/Restart");
		CHECK(after.at("creator") == "Me");
		CHECK(after.at("editor") == true);
		CHECK(after.at("controls") == before.at("controls"));
		CHECK(after.at("pages") == before.at("pages"));
		CHECK(after.at("page") == before.at("page"));
		CHECK(after.at("controls")[0].at("message").at("channel") == 5);
		CHECK(after.at("controls")[0].at("message").at("maximum") == 100);
		CHECK(after.at("controls")[0].at("x") == 2.0);
		CHECK(after.at("pages")[0].at("mappings").at("Knob").at("target").at("command") == "transport.play");
	}
}
