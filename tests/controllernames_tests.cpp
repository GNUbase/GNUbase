// SPDX-License-Identifier: GPL-3.0-or-later
// Custom names for MIDI controllers (#1870, docs/features/controller-names.md): the names of CC, RPN and NRPN
// controllers, global and per MIDI device, with the standard names to reset to; the app side is in
// tests/controllernames_ui_tests.cpp.
#include "engine/engine.h"
#include "engine/midi/controllernames.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <utility>

using Catch::Matchers::ContainsSubstring;
using namespace gnubase;
using engine::Json;

namespace
{
	Json run(engine::Client& client, const std::string& command, Json parameters = Json::object())
	{
		const engine::Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	std::string reject(engine::Client& client, const std::string& command, Json parameters)
	{
		const engine::Result result = client.call(command, std::move(parameters));
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	// The entry of midiController.names for a controller, null if it has none.
	Json entry(engine::Client& client, const std::string& kind, int number, const std::string& device = "")
	{
		Json parameters = Json::object();
		if (!device.empty())
			parameters["device"] = device;
		const Json listed = run(client, "midiController.names", parameters);
		for (const Json& each : listed.at("names"))
			if (each.at("kind") == kind && each.at("number") == number)
				return each;
		return nullptr;
	}
}

TEST_CASE("controllers have their standard names until they are renamed, and reset to them", "[unit]")
{
	engine::Engine engine;
	engine::Client client(engine);
	CHECK(entry(client, "controller", 1) ==
		Json{{"kind", "controller"}, {"number", 1}, {"name", "Modulation"}, {"label", "Modulation (CC 1)"},
			{"source", "standard"}, {"standard", "Modulation"}});
	CHECK(entry(client, "controller", 74).is_null());
	CHECK(entry(client, "registered", 0).at("label") == "Pitch Bend Sensitivity (RPN 0/0)");

	CHECK(
		run(client, "midiController.setName", {{"kind", "controller"}, {"number", 74}, {"name", "  Filter Cutoff "}}) ==
		Json{{"kind", "controller"}, {"number", 74}, {"name", "Filter Cutoff"}, {"label", "Filter Cutoff (CC 74)"},
			{"source", "global"}});
	run(client, "midiController.setName", {{"kind", "controller"}, {"number", 1}, {"name", "Vibrato"}});
	run(client, "midiController.setName", {{"kind", "assignable"}, {"number", 129}, {"name", "Drive"}});
	run(client, "midiController.setName", {{"kind", "registered"}, {"number", 5}, {"name", "Depth"}});
	CHECK(run(client, "settings.get", {{"key", "midi.controllerNames"}}).at("value") ==
		Json{{"controller", {{"74", "Filter Cutoff"}, {"1", "Vibrato"}}}, {"assignable", {{"129", "Drive"}}},
			{"registered", {{"5", "Depth"}}}});
	CHECK(entry(client, "controller", 1).at("label") == "Vibrato (CC 1)");
	CHECK(entry(client, "controller", 1).at("standard") == "Modulation");
	CHECK(entry(client, "assignable", 129).at("label") == "Drive (NRPN 1/1)");
	CHECK(entry(client, "registered", 5).at("label") == "Depth (RPN 0/5)");

	// Reset gives the standard name back, or none; resetting a controller without a name changes nothing.
	run(client, "midiController.resetName", {{"kind", "controller"}, {"number", 1}});
	run(client, "midiController.resetName", {{"kind", "controller"}, {"number", 74}});
	run(client, "midiController.resetName", {{"kind", "controller"}, {"number", 75}});
	run(client, "midiController.resetName", {{"kind", "registered"}, {"number", 5}});
	CHECK(entry(client, "controller", 1).at("name") == "Modulation");
	CHECK(entry(client, "controller", 74).is_null());
	CHECK(entry(client, "registered", 5).at("name") == "Modulation Depth Range");
	CHECK(run(client, "settings.get", {{"key", "midi.controllerNames"}}).at("value") ==
		Json{{"assignable", {{"129", "Drive"}}}});

	CHECK_THAT(reject(client, "midiController.setName", {{"kind", "controller"}, {"number", 128}, {"name", "X"}}),
		ContainsSubstring("0 to 127"));
	CHECK_THAT(reject(client, "midiController.setName", {{"kind", "controller"}, {"number", 3}, {"name", " "}}),
		ContainsSubstring("empty"));
	CHECK(!client.call("midiController.setName", {{"kind", "pitchBend"}, {"number", 0}, {"name", "X"}}).ok());
	CHECK(!client.call("midiController.setName", {{"kind", "registered"}, {"number", 16384}, {"name", "X"}}).ok());
	CHECK(
		!client.call("settings.set", {{"key", "midi.controllerNames"}, {"value", {{"controller", {{"1", ""}}}}}}).ok());
}

TEST_CASE("a MIDI device's names for a controller override the global ones, for that device only", "[unit]")
{
	engine::Engine engine;
	engine::Client client(engine);
	run(client, "midiDevice.install", {{"name", "Synth"}});
	run(client, "midiDevice.install", {{"name", "Other"}});
	run(client, "midiController.setName", {{"kind", "controller"}, {"number", 74}, {"name", "Brightness"}});
	run(client, "midiController.setName",
		{{"kind", "controller"}, {"number", 74}, {"name", "Filter Cutoff"}, {"device", "Synth"}});
	run(client, "midiController.setName",
		{{"kind", "controller"}, {"number", 75}, {"name", "Resonance"}, {"device", "Synth"}});

	CHECK(entry(client, "controller", 74).at("name") == "Brightness");
	CHECK(entry(client, "controller", 74, "Other").at("name") == "Brightness");
	CHECK(entry(client, "controller", 74, "Synth") ==
		Json{{"kind", "controller"}, {"number", 74}, {"name", "Filter Cutoff"}, {"label", "Filter Cutoff (CC 74)"},
			{"source", "device"}});
	CHECK(entry(client, "controller", 75).is_null());
	CHECK(entry(client, "controller", 75, "Other").is_null());
	CHECK(entry(client, "controller", 75, "Synth").at("name") == "Resonance");
	CHECK(run(client, "settings.get", {{"key", "midi.devices"}}).at("value").at("Synth").at("controllerNames") ==
		Json{{"controller", {{"74", "Filter Cutoff"}, {"75", "Resonance"}}}});
	CHECK_THAT(reject(client, "midiController.names", {{"device", "Missing"}}), ContainsSubstring("no MIDI device"));
	CHECK_THAT(reject(client, "midiController.setName",
				   {{"kind", "controller"}, {"number", 1}, {"name", "X"}, {"device", "Missing"}}),
		ContainsSubstring("no MIDI device Missing"));

	// Resetting the device's name shows the global one there again, and the last name takes the key away.
	run(client, "midiController.resetName", {{"kind", "controller"}, {"number", 74}, {"device", "Synth"}});
	CHECK(entry(client, "controller", 74, "Synth").at("name") == "Brightness");
	run(client, "midiController.resetName", {{"kind", "controller"}, {"number", 75}, {"device", "Synth"}});
	CHECK(!run(client, "settings.get", {{"key", "midi.devices"}}).at("value").at("Synth").contains("controllerNames"));

	// midiDevice.set keeps a device's names unless it gives others, and an empty set takes them away.
	run(client, "midiController.setName",
		{{"kind", "registered"}, {"number", 0}, {"name", "Bend Range"}, {"device", "Synth"}});
	run(client, "midiDevice.set", {{"name", "Synth"}, {"banks", Json::array()}});
	CHECK(entry(client, "registered", 0, "Synth").at("name") == "Bend Range");
	run(client, "midiDevice.set",
		{{"name", "Synth"}, {"banks", Json::array()}, {"controllerNames", {{"controller", {{"7", "Level"}}}}}});
	CHECK(entry(client, "registered", 0, "Synth").at("name") == "Pitch Bend Sensitivity");
	CHECK(entry(client, "controller", 7, "Synth").at("name") == "Level");
	run(client, "midiDevice.set", {{"name", "Synth"}, {"banks", Json::array()}, {"controllerNames", Json::object()}});
	CHECK(!run(client, "settings.get", {{"key", "midi.devices"}}).at("value").at("Synth").contains("controllerNames"));
}

TEST_CASE("the names are saved in the settings and in a MIDI device setup file", "[unit]")
{
	const test::TempDir dir;
	const std::string path = (dir.path() / "Setup.xml").u8string();
	const Json names = {{"controller", {{"1", "Vibrato"}, {"74", "Filter <Cutoff>"}}},
		{"registered", {{"2", "Coarse"}}}, {"assignable", {{"300", "Drive & Mix"}}}};
	{
		engine::Engine engine(audio::makeBackends(), dir.path());
		engine::Client client(engine);
		run(client, "midiDevice.install", {{"name", "Synth"}});
		run(client, "midiDevice.set", {{"name", "Synth"}, {"banks", Json::array()}, {"controllerNames", names}});
		run(client, "midiController.setName", {{"kind", "controller"}, {"number", 11}, {"name", "Swell"}});
		run(client, "midiDevice.export", {{"path", path}});
	}
	// A new engine reads the settings file: the global names and the device's.
	{
		engine::Engine engine(audio::makeBackends(), dir.path());
		engine::Client client(engine);
		CHECK(run(client, "settings.get", {{"key", "midi.controllerNames"}}).at("value") ==
			Json{{"controller", {{"11", "Swell"}}}});
		CHECK(entry(client, "controller", 74, "Synth").at("name") == "Filter <Cutoff>");
		CHECK(entry(client, "controller", 11, "Synth").at("name") == "Swell");
	}
	// Import Setup brings the device's names back, Read Setup lists them.
	engine::Engine engine;
	engine::Client client(engine);
	const Json read = run(client, "midiDevice.readSetup", {{"path", path}}).at("devices");
	REQUIRE(read.size() == 1);
	CHECK(read[0].at("controllerNames") == names);
	run(client, "midiDevice.import", {{"path", path}});
	CHECK(entry(client, "assignable", 300, "Synth").at("label") == "Drive & Mix (NRPN 2/44)");
	CHECK(
		run(client, "settings.get", {{"key", "midi.devices"}}).at("value").at("Synth").at("controllerNames") == names);

	// A setup without names, as earlier versions wrote, installs a device without them, and a broken one is refused.
	const auto refused = [&](const std::string& text)
	{
		const std::string file = (dir.path() / "Broken.xml").u8string();
		std::ofstream(std::filesystem::u8path(file), std::ios::binary) << text;
		return reject(client, "midiDevice.import", {{"path", file}});
	};
	CHECK_THAT(refused(R"(<MidiDevices><Device name="A"><ControllerName kind="controller" number="128" name="X"/>)"
					   "</Device></MidiDevices>"),
		ContainsSubstring("range"));
	CHECK_THAT(refused(R"(<MidiDevices><Device name="A"><ControllerName kind="pitch" number="1" name="X"/>)"
					   "</Device></MidiDevices>"),
		ContainsSubstring("controllerNames"));
	CHECK_THAT(refused(R"(<MidiDevices><Device name="A"><ControllerName kind="controller" number="1" name=""/>)"
					   "</Device></MidiDevices>"),
		ContainsSubstring("controllerNames"));
}

TEST_CASE(
	"the controller label lists the name with the number, and a lookup ignores values that aren't names", "[unit]")
{
	using engine::midi::controllerLabel;
	using engine::midi::controllerName;
	const Json global = {{"controller", {{"1", "Vibrato"}, {"2", 5}}}, {"registered", "broken"}};
	const Json device = {{"controller", {{"1", "Vib"}}}};
	CHECK(controllerLabel(global, nullptr, "controller", 1) == "Vibrato (CC 1)");
	CHECK(controllerLabel(global, &device, "controller", 1) == "Vib (CC 1)");
	CHECK(controllerLabel(global, &device, "controller", 2) == "CC 2");
	CHECK(controllerLabel(global, &device, "registered", 0) == "Pitch Bend Sensitivity (RPN 0/0)");
	CHECK(controllerLabel(Json::object(), nullptr, "assignable", 16383) == "NRPN 127/127");
	CHECK(controllerName(Json(nullptr), nullptr, "controller", 64) == "Sustain");
	CHECK(controllerName(global, nullptr, "controller", 64) == "Sustain");
}
