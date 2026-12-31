// SPDX-License-Identifier: GPL-3.0-or-later
// A MIDI device's structure (#877, the separate document MIDI Devices pp. 7-8, 21-32): nodes with variables and
// parameters that send controllers and SysEx messages, controls assigned to them, and snapshots of their values.
#include "engine/engine.h"
#include "platform/audio/device.h"
#include "platform/hosttime.h"
#include "platform/midi/dummyport.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;

namespace
{
	using Bytes = std::vector<std::vector<int>>;

	std::vector<std::unique_ptr<gnubase::midi::Backend>> list(std::unique_ptr<gnubase::midi::Backend> backend)
	{
		std::vector<std::unique_ptr<gnubase::midi::Backend>> backends;
		backends.push_back(std::move(backend));
		return backends;
	}

	// An engine with the installed device "Rack" on the dummy loopback "Synth", and the messages that arrive there.
	struct Rack
	{
		Rack() : Rack(std::make_unique<gnubase::midi::DummyBackend>()) {}

		explicit Rack(std::unique_ptr<gnubase::midi::DummyBackend> dummy) : Rack(std::move(dummy), {}) {}

		// An engine whose user settings, and with them the pictures of the device panels, are in settingsDirectory.
		Rack(std::unique_ptr<gnubase::midi::DummyBackend> dummy, const std::filesystem::path& settingsDirectory)
			: backend(*dummy), engine(gnubase::audio::makeBackends(), settingsDirectory, list(std::move(dummy)))
		{
			backend.addLoopback("Synth");
			run("midiDevice.install", {{"name", "Rack"}});
			run("midi.setPort", {{"backend", "dummy"}, {"id", "Synth"}, {"input", true}, {"visible", false}});
			input = backend.openInput("Synth",
				[this](const gnubase::audio::MidiMessage& message, gnubase::HostTime)
				{
					const std::scoped_lock lock(mutex);
					arrived.emplace_back(message.bytes.begin(), message.bytes.begin() + message.size);
				});
			set({{"output", "dummy/out/Synth"}});
		}

		Json run(const std::string& command, Json parameters)
		{
			const Result result = client.call(command, std::move(parameters));
			INFO(command << " failed: " << result.error);
			REQUIRE(result.ok());
			return result.value;
		}

		std::string reject(const std::string& command, Json parameters)
		{
			const Result result = client.call(command, std::move(parameters));
			INFO(command << " succeeded: " << result.value.dump());
			REQUIRE(!result.ok());
			return result.error;
		}

		static Json change(const Json& parts)
		{
			Json parameters = {{"name", "Rack"}, {"banks", Json::array()}};
			parameters.update(parts);
			return parameters;
		}

		Json set(const Json& parts) { return run("midiDevice.set", change(parts)).at("device"); }
		std::string refused(const Json& parts) { return reject("midiDevice.set", change(parts)); }

		// The bytes that a parameter's message has.
		std::vector<int> message(const std::string& node, const std::string& parameter, int value)
		{
			return run("midiDevice.parameterMessage",
				{{"device", "Rack"}, {"node", node}, {"parameter", parameter}, {"value", value}})
				.at("bytes")
				.get<std::vector<int>>();
		}

		// The messages that arrived since the last call, once there are count of them, at most 10 s.
		Bytes take(size_t count)
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
			for (;;)
			{
				{
					const std::scoped_lock lock(mutex);
					if (arrived.size() >= count || std::chrono::steady_clock::now() > deadline)
						return std::exchange(arrived, {});
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		}

		gnubase::midi::DummyBackend& backend;
		Engine engine;
		Client client{engine};
		std::mutex mutex;
		Bytes arrived;
		std::unique_ptr<gnubase::midi::Input> input; // before what its receiver fills goes
	};

	// The document's tutorial (pp. 28-32): one SysEx message, whose device id, part and data parameters set.
	Json tutorialMessage()
	{
		return {{"name", "DataSet1"}, {"bytes", {0xF0, 0x41, 0x10, 0x6A, 0x12, 0, 0, 0, 0, 0, 0, 0xF7}},
			{"checksum", "roland"},
			{"values",
				{{{"name", "DevID"}, {"byte", 2}, {"bits", 4}}, {{"name", "Address3"}, {"byte", 7}},
					{{"name", "Address4"}, {"byte", 8}}, {{"name", "Data"}, {"byte", 9}}}}};
	}

	Json tutorialNodes()
	{
		const Json scale = {{"name", "C"}, {"default", 64}, {"sysex", "DataSet1"},
			{"values", {{"DevID", "DevID"}, {"Address3", "Part+15"}, {"Address4", "0"}}}};
		Json next = scale;
		next["name"] = "D";
		next["values"]["Address4"] = "2 * (3 - 2)";
		return {{{"path", ""}, {"variables", {{"DevID", 0}}}},
			{{"path", "Scale Tune 1"}, {"variables", {{"Part", 1}}}, {"parameters", {scale, next}}},
			{{"path", "Scale Tune 2"}, {"variables", {{"Part", 2}}}, {"sameAs", "Scale Tune 1"}},
			{{"path", "Drums"}, {"channel", 10}},
			{{"path", "Drums/Kick"}, {"parameters", {{{"name", "Level"}, {"controller", 7}, {"max", 100}}}}}};
	}
}

TEST_CASE("a MIDI device's parameters send controllers and SysEx messages with their formulas", "[integration]")
{
	Rack rack;
	const Json nodes = tutorialNodes();
	const Json messages = Json::array({tutorialMessage()});
	const Json device = rack.set({{"nodes", nodes}, {"sysexMessages", messages}});
	CHECK(device.at("nodes") == nodes);
	CHECK(rack.set(Json::object()).at("sysexMessages") == messages); // kept when left out

	const auto set = [&](const std::string& node, const std::string& parameter, int value)
	{
		return rack.run("midiDevice.setParameter",
			{{"device", "Rack"}, {"node", node}, {"parameter", parameter}, {"value", value}});
	};
	// The part's address comes from its variable, the device id from the device's; Roland's checksum of the address
	// and data. The second node shares the first one's parameters, at values of its own.
	CHECK(set("Scale Tune 1", "C", 64) == Json{{"sent", true}});
	set("Scale Tune 2", "D", 1);
	set("Drums/Kick", "Level", 99); // on the channel of the node above
	CHECK(rack.take(3) ==
		Bytes{{0xF0, 0x41, 0x10, 0x6A, 0x12, 0, 0, 0x10, 0, 0x40, 0x30, 0xF7},
			{0xF0, 0x41, 0x10, 0x6A, 0x12, 0, 0, 0x11, 2, 1, 0x6C, 0xF7}, {0xB9, 7, 99}});
	CHECK(rack.run("midiDevice.parameterValues", {{"device", "Rack"}}).at("nodes") ==
		Json{{"", Json::object()}, {"Scale Tune 1", {{"C", 64}, {"D", 64}}}, {"Scale Tune 2", {{"C", 64}, {"D", 1}}},
			{"Drums", Json::object()}, {"Drums/Kick", {{"Level", 99}}}});

	// A preview sends nothing, and shows the value the parameter has without one.
	CHECK(rack.message("Scale Tune 1", "C", 0).at(10) == 0x70);
	CHECK(rack.run("midiDevice.parameterMessage", {{"device", "Rack"}, {"node", "Drums/Kick"}, {"parameter", "Level"}})
			  .at("bytes") == Json({0xB9, 7, 99}));
	CHECK(rack.take(0).empty());

	// Values outside the range, and nodes and parameters it doesn't have.
	const auto refused = [&](const std::string& node, const std::string& parameter, int value)
	{
		return rack.reject("midiDevice.setParameter",
			{{"device", "Rack"}, {"node", node}, {"parameter", parameter}, {"value", value}});
	};
	CHECK_THAT(refused("Drums/Kick", "Level", 101), ContainsSubstring("range"));
	CHECK_THAT(refused("Drums/Kick", "Pan", 1), ContainsSubstring("Drums/Kick has no parameter Pan"));
	CHECK_THAT(refused("Other", "C", 1), ContainsSubstring("Other has no parameter C"));

	// A formula may name a variable that comes later (p. 31), but nothing is sent or kept until it is there.
	Json without = nodes;
	without[0].erase("variables");
	rack.set({{"nodes", without}});
	CHECK_THAT(refused("Scale Tune 1", "C", 3), ContainsSubstring("names DevID"));
	CHECK(rack.run("midiDevice.parameterValues", {{"device", "Rack"}}).at("nodes").at("Scale Tune 1").at("C") == 64);
	// A value its bits can't hold.
	Json large = nodes;
	large[0]["variables"]["DevID"] = 16;
	rack.set({{"nodes", large}});
	CHECK_THAT(refused("Scale Tune 1", "C", 3), ContainsSubstring("outside 0 to 15"));

	// Without an output it keeps the value and says that it sent nothing.
	rack.set({{"nodes", nodes}, {"output", ""}});
	CHECK(set("Scale Tune 1", "C", 5) == Json{{"sent", false}});
	CHECK(rack.run("midiDevice.parameterValues", {{"device", "Rack"}}).at("nodes").at("Scale Tune 1").at("C") == 5);
	CHECK(!rack.set({{"nodes", Json::array()}, {"sysexMessages", Json::array()}}).contains("nodes"));
}

TEST_CASE("a SysEx message's values take the bits they are given", "[integration]")
{
	// The document's examples, pp. 26-27: a value of eight bits, four in each of two bytes, and two values in one byte.
	Rack rack;
	const auto message = [&](const Json& values, const Json& formulas, int value)
	{
		rack.set({{"sysexMessages",
					  Json::array({{{"name", "M"}, {"bytes", {0xF0, 0x23, 0x12, 0x6B, 1, 2, 0, 0, 0xF7}},
						  {"values", values}}})},
			{"nodes",
				Json::array({{{"path", ""},
					{"parameters",
						{{{"name", "P"}, {"sysex", "M"}, {"max", 255}, {"values", formulas}},
							{{"name", "Phase"}, {"controller", 1}, {"default", 5}}}}}})}});
		const std::vector<int> bytes = rack.message("", "P", value);
		return std::vector<int>{bytes.at(6), bytes.at(7)};
	};
	const Json none = Json::object();
	Json sample = {{"name", "Sample NR"}, {"byte", 7}, {"bits", 8}, {"bitsPerByte", 4}};
	CHECK(message(Json::array({sample}), none, 0xAB) == std::vector<int>{0x0A, 0x0B});
	sample["byte"] = 6;
	sample["lowFirst"] = true;
	CHECK(message(Json::array({sample}), none, 0xAB) == std::vector<int>{0x0B, 0x0A});
	const Json type = {{"name", "LFO Type"}, {"byte", 6}, {"bits", 3}, {"bitOffset", 4}};
	const Json phase = {{"name", "LFO Phase"}, {"byte", 6}, {"bits", 4}};
	// x goes to the last value without a formula; another one names a parameter of the node, at the value it has.
	CHECK(message({phase, type}, {{"LFO Phase", "2*Phase - 1"}}, 3) == std::vector<int>{0x39, 0});
	CHECK(message({type, phase}, none, 3) == std::vector<int>{0x03, 0});
}

TEST_CASE("midiDevice.set refuses a structure that can't be", "[integration]")
{
	Rack rack;
	const Json nodes = tutorialNodes();
	const Json message = tutorialMessage();
	const auto refusedNodes = [&](const auto& change)
	{
		Json changed = nodes;
		change(changed);
		return rack.refused({{"nodes", changed}, {"sysexMessages", Json::array({message})}});
	};
	CHECK_THAT(refusedNodes([](Json& each) { each.push_back(each[3]); }), ContainsSubstring("two nodes Drums"));
	CHECK_THAT(refusedNodes([](Json& each) { each.erase(3); }), ContainsSubstring("needs its parent Drums"));
	CHECK_THAT(refusedNodes([](Json& each) { each[3]["path"] = "Drums/"; }), ContainsSubstring("needs a name"));
	CHECK_THAT(refusedNodes([](Json& each) { each[2]["sameAs"] = "Scale Tune 2"; }), ContainsSubstring("can't have"));
	CHECK_THAT(refusedNodes([](Json& each) { each[2]["parameters"] = each[1]["parameters"]; }),
		ContainsSubstring("none of its own"));
	CHECK_THAT(refusedNodes([](Json& each) { each[1]["variables"]["2nd"] = 1; }), ContainsSubstring("letters"));
	CHECK_THAT(refusedNodes([](Json& each) { each[1]["variables"]["x"] = 1; }), ContainsSubstring("other than x"));
	CHECK_THAT(refusedNodes([](Json& each) { each[1]["parameters"][1]["name"] = "C"; }), ContainsSubstring("twice"));
	CHECK_THAT(refusedNodes([](Json& each) { each[1]["parameters"][0]["controller"] = 1; }),
		ContainsSubstring("either a controller or a SysEx message"));
	CHECK_THAT(refusedNodes([](Json& each) { each[1]["parameters"][0]["sysex"] = "Other"; }),
		ContainsSubstring("SysEx message Other"));
	CHECK_THAT(refusedNodes([](Json& each) { each[1]["parameters"][0]["values"]["Other"] = "1"; }),
		ContainsSubstring("a formula for Other"));
	CHECK_THAT(refusedNodes([](Json& each) { each[1]["parameters"][0]["default"] = 128; }),
		ContainsSubstring("min <= default <= max"));
	CHECK_THAT(refusedNodes([](Json& each) { each[4]["parameters"][0]["max"] = 128; }), ContainsSubstring("0 to 127"));
	for (const char* formula : {"", "1+", "(1", "1 2", "Part/2", "*2", "1)", "1.5"})
	{
		INFO(formula);
		CHECK_THAT(refusedNodes([&](Json& each) { each[1]["parameters"][0]["values"]["Address3"] = formula; }),
			ContainsSubstring("can't be read"));
	}

	const auto refusedMessage = [&](const auto& change)
	{
		Json changed = message;
		change(changed);
		return rack.refused({{"sysexMessages", Json::array({changed})}});
	};
	CHECK_THAT(refusedMessage([](Json& each) { each["bytes"][0] = 0x41; }), ContainsSubstring("F0 first"));
	CHECK_THAT(refusedMessage([](Json& each) { each["bytes"][1] = 0x80; }), ContainsSubstring("up to 7F"));
	CHECK_THAT(refusedMessage([](Json& each) { each["checksumFrom"] = 10; }), ContainsSubstring("checksum"));
	CHECK_THAT(refusedMessage([](Json& each) { each["values"][3]["byte"] = 10; }), ContainsSubstring("outside"));
	CHECK_THAT(refusedMessage([](Json& each) { each["values"][3]["byte"] = 8; }), ContainsSubstring("overlaps"));
	CHECK_THAT(refusedMessage([](Json& each) { each["values"][0]["bitOffset"] = 4; }), ContainsSubstring("7 bits"));
	CHECK_THAT(rack.refused({{"sysexMessages", {message, message}}}), ContainsSubstring("DataSet1"));
	CHECK(!rack.set(Json::object()).contains("nodes"));
}

TEST_CASE(
	"controls assigned to one parameter of a MIDI device move together, and snapshots restore them", "[integration]")
{
	Rack rack;
	const Json panel = {{"name", "Main"}, {"channel", 2},
		{"controls",
			{{{"name", "Knob"}, {"node", "Drums/Kick"}, {"parameter", "Level"}},
				{{"name", "Fader"}, {"kind", "fader"}, {"node", "Drums/Kick"}, {"parameter", "Level"}},
				{{"name", "Mute"}, {"kind", "switch"}, {"node", "Drums/Kick"}, {"parameter", "Level"}},
				{{"name", "Cutoff"}, {"controller", 74}}}}};
	rack.set({{"nodes", tutorialNodes()}, {"sysexMessages", {tutorialMessage()}}, {"panels", {panel}}});
	const auto move = [&](const std::string& control, int value)
	{ return Json{{"device", "Rack"}, {"panel", "Main"}, {"control", control}, {"value", value}}; };
	const auto values = [&]
	{ return rack.run("midiDevice.panelValues", {{"device", "Rack"}}).at("panels").at("Main"); };
	rack.run("midiDevice.sendControl", move("Knob", 100));
	CHECK(rack.take(1) == Bytes{{0xB9, 7, 100}});
	CHECK(values() == Json{{"Knob", 100}, {"Fader", 100}, {"Mute", 100}, {"Cutoff", 0}});
	for (const char* control : {"Fader", "Knob", "Mute"})
		CHECK(gnubase::test::waitForEvent(rack.client, "midiDevice.controlChanged") ==
			Json{{"device", "Rack"}, {"panel", "Main"}, {"control", control}, {"value", 100}});
	// The range is the parameter's.
	CHECK_THAT(rack.reject("midiDevice.sendControl", move("Fader", 101)), ContainsSubstring("range"));
	CHECK_THAT(rack.reject("midiDevice.sendControl", move("Mute", 50)), ContainsSubstring("min or its max"));

	// A snapshot of the device has its parameters and the controls without one; a node's has only the node's. Storing
	// one again replaces it.
	rack.run("midiDevice.sendControl", move("Cutoff", 20));
	rack.run("midiDevice.storeSnapshot", {{"device", "Rack"}, {"name", "Loud"}, {"folder", "Studio/Drums"}});
	rack.run("midiDevice.storeSnapshot", {{"device", "Rack"}, {"name", "Kit"}, {"node", "Drums"}});
	rack.run("midiDevice.sendControl", move("Cutoff", 30));
	rack.run("midiDevice.storeSnapshot", {{"device", "Rack"}, {"name", "Loud"}, {"folder", "Studio/Drums"}});
	rack.take(2);
	const Json device = rack.set(Json::object());
	REQUIRE(device.at("snapshots").size() == 2);
	CHECK(device.at("snapshots")[0].at("controls") == Json{{"Main", {{"Cutoff", 30}}}});
	CHECK(device.at("snapshots")[0].at("folder") == "Studio/Drums");
	CHECK(device.at("snapshots")[1] ==
		Json{{"name", "Kit"}, {"node", "Drums"},
			{"parameters", {{"Drums", Json::object()}, {"Drums/Kick", {{"Level", 100}}}}}});
	CHECK_THAT(rack.reject("midiDevice.storeSnapshot", {{"device", "Rack"}, {"name", "A"}, {"node", "Other"}}),
		ContainsSubstring("no node Other"));
	CHECK_THAT(rack.refused({{"snapshots", {{{"name", "A"}, {"folder", 1}}}}}), ContainsSubstring("folder"));

	rack.run("midiDevice.sendControl", move("Knob", 1));
	rack.run("midiDevice.sendControl", move("Cutoff", 2));
	rack.take(2);
	CHECK(rack.run("midiDevice.recallSnapshot", {{"device", "Rack"}, {"name", "Kit"}}) == Json{{"sent", true}});
	CHECK(rack.take(1) == Bytes{{0xB9, 7, 100}});
	CHECK(values() == Json{{"Knob", 100}, {"Fader", 100}, {"Mute", 100}, {"Cutoff", 2}});
	rack.run("midiDevice.recallSnapshot", {{"device", "Rack"}, {"name", "Loud"}, {"folder", "Studio/Drums"}});
	const Bytes all = rack.take(6);
	REQUIRE(all.size() == 6); // four SysEx parameters, the kick's level and the controller
	CHECK(all[4] == std::vector<int>{0xB9, 7, 100});
	CHECK(all[5] == std::vector<int>{0xB1, 74, 30});
	CHECK(values().at("Cutoff") == 30);
	CHECK_THAT(rack.reject("midiDevice.recallSnapshot", {{"device", "Rack"}, {"name", "Other"}}),
		ContainsSubstring("no snapshot Other"));

	// Values that left their range are neither sent nor kept: the parameter and the control keep what they have.
	Json narrow = tutorialNodes();
	narrow[4]["parameters"][0]["max"] = 90;
	Json narrowPanel = panel;
	narrowPanel["controls"][3]["max"] = 25;
	rack.set({{"nodes", narrow}, {"panels", {narrowPanel}}});
	rack.run("midiDevice.sendControl", move("Knob", 50));
	rack.run("midiDevice.sendControl", move("Cutoff", 5));
	rack.take(2);
	rack.run("midiDevice.recallSnapshot", {{"device", "Rack"}, {"name", "Loud"}, {"folder", "Studio/Drums"}});
	CHECK(rack.take(4).size() == 4); // the SysEx parameters only
	CHECK(values().at("Knob") == 50);
	CHECK(values().at("Cutoff") == 5);

	// A formula that fails keeps all of the snapshot's values out, also those before it.
	Json failing = tutorialNodes();
	failing[4]["parameters"].push_back({{"name", "Bad"}, {"sysex", "DataSet1"}, {"values", {{"DevID", "Missing"}}}});
	rack.set({{"nodes", failing}, {"panels", {panel}}});
	rack.run("midiDevice.storeSnapshot", {{"device", "Rack"}, {"name", "Bad"}});
	rack.run("midiDevice.sendControl", move("Knob", 51));
	rack.take(1);
	CHECK_THAT(rack.reject("midiDevice.recallSnapshot", {{"device", "Rack"}, {"name", "Bad"}}),
		ContainsSubstring("names Missing"));
	CHECK(rack.take(0).empty());
	CHECK(values().at("Knob") == 51);
	rack.set({{"nodes", tutorialNodes()}, {"panels", {panel}}, {"snapshots", device.at("snapshots")}});

	// A control's parameter has to be there, and the control has no controller or range of its own.
	CHECK_THAT(rack.refused({{"nodes", Json::array()}}), ContainsSubstring("Knob of Main is assigned to"));
	Json both = panel;
	both["controls"][0]["controller"] = 1;
	CHECK_THAT(rack.refused({{"panels", {both}}}), ContainsSubstring("range of its own"));

	// Export Setup and Import Setup carry all of it.
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "Rack.xml").u8string();
	rack.run("midiDevice.export", {{"path", path}});
	Json imported = rack.run("midiDevice.readSetup", {{"path", path}}).at("devices").at(0);
	for (const char* part : {"panels", "nodes", "sysexMessages"})
		CHECK(imported.at(part) == device.at(part));
	// Nodes without parameters have no values to write.
	CHECK(imported.at("snapshots")[0].at("controls") == device.at("snapshots")[0].at("controls"));
	CHECK(imported.at("snapshots")[0].at("folder") == "Studio/Drums");
	CHECK(imported.at("snapshots")[1].at("parameters") == Json{{"Drums/Kick", {{"Level", 100}}}});
}

TEST_CASE("snapshots of one name in different folders are separate", "[integration]")
{
	Rack rack;
	rack.set({{"nodes",
		Json::array({{{"path", ""},
			{"parameters", {{{"name", "Level"}, {"controller", 7}}, {{"name", "Tone"}, {"controller", 74}}}}}})}});
	const auto set = [&](const std::string& parameter, int value)
	{ rack.run("midiDevice.setParameter", {{"device", "Rack"}, {"parameter", parameter}, {"value", value}}); };
	const auto value = [&](const std::string& parameter)
	{
		return rack.run("midiDevice.parameterValues", {{"device", "Rack"}}).at("nodes").at("").at(parameter).get<int>();
	};
	const auto place = [](const std::string& name, const std::string& folder)
	{
		Json parameters = {{"device", "Rack"}, {"name", name}};
		if (!folder.empty())
			parameters["folder"] = folder;
		return parameters;
	};
	const auto store = [&](const std::string& name, const std::string& folder)
	{ rack.run("midiDevice.storeSnapshot", place(name, folder)); };
	const auto recall = [&](const std::string& name, const std::string& folder)
	{ return rack.run("midiDevice.recallSnapshot", place(name, folder)); };
	const auto snapshots = [&] { return rack.set(Json::object()).at("snapshots"); };

	// The same name in two folders, each with values of its own; a top-level snapshot stays in place when stored
	// again.
	set("Level", 5);
	set("Tone", 1);
	store("Drums", "");
	set("Level", 10);
	set("Tone", 2);
	store("Drums", "Verse");
	set("Level", 20);
	set("Tone", 3);
	store("Drums", "Chorus");
	set("Level", 6);
	set("Tone", 4);
	store("Drums", "");
	Json stored = snapshots();
	REQUIRE(stored.size() == 3);
	CHECK(stored[0].at("name") == "Drums");
	CHECK(!stored[0].contains("folder"));
	CHECK(stored[0].at("parameters").at("") == Json{{"Level", 6}, {"Tone", 4}});
	CHECK(stored[1].at("folder") == "Verse");
	CHECK(stored[1].at("parameters").at("") == Json{{"Level", 10}, {"Tone", 2}});
	CHECK(stored[2].at("folder") == "Chorus");
	CHECK(stored[2].at("parameters").at("") == Json{{"Level", 20}, {"Tone", 3}});

	// Each recalls its own values; without a folder the top level is meant.
	set("Level", 0);
	set("Tone", 0);
	recall("Drums", "Verse");
	CHECK(value("Level") == 10);
	CHECK(value("Tone") == 2);
	recall("Drums", "Chorus");
	CHECK(value("Level") == 20);
	CHECK(value("Tone") == 3);
	recall("Drums", "");
	CHECK(value("Level") == 6);
	CHECK(value("Tone") == 4);

	// A name only in folders names them when it is recalled without one.
	store("Snare", "Verse");
	store("Snare", "Chorus");
	CHECK_THAT(
		rack.reject("midiDevice.recallSnapshot", {{"device", "Rack"}, {"name", "Snare"}}), ContainsSubstring("Verse"));
	CHECK_THAT(
		rack.reject("midiDevice.recallSnapshot", {{"device", "Rack"}, {"name", "Snare"}}), ContainsSubstring("Chorus"));
	CHECK_THAT(rack.reject("midiDevice.recallSnapshot", {{"device", "Rack"}, {"name", "Snare"}, {"folder", "Live"}}),
		ContainsSubstring("Verse"));

	// Storing one again replaces only that folder's and leaves the others alone and in place.
	set("Level", 11);
	set("Tone", 5);
	store("Drums", "Verse");
	Json changed = snapshots();
	REQUIRE(changed.size() == 5);
	CHECK(changed[0].at("parameters").at("") == Json{{"Level", 6}, {"Tone", 4}});
	CHECK(changed[1].at("folder") == "Verse");
	CHECK(changed[1].at("parameters").at("") == Json{{"Level", 11}, {"Tone", 5}});
	CHECK(changed[2].at("folder") == "Chorus");
	CHECK(changed[2].at("parameters").at("") == Json{{"Level", 20}, {"Tone", 3}});

	// Equal names in different folders are allowed; the same name twice in one folder is refused.
	CHECK_THAT(rack.refused({{"snapshots",
				   {{{"name", "Drums"}, {"folder", "Verse"}}, {{"name", "Drums"}, {"folder", "Verse"}}}}}),
		ContainsSubstring("more than once"));
	CHECK_THAT(
		rack.refused({{"snapshots", {{{"name", "Drums"}}, {{"name", "Drums"}}}}}), ContainsSubstring("more than once"));
	Json kept = Json::array();
	for (size_t i = 0; i < changed.size(); ++i)
		if (i != 2) // removes Chorus / Drums only
			kept.push_back(changed[i]);
	Json edited = rack.set({{"snapshots", kept}}).at("snapshots");
	REQUIRE(edited.size() == 4);
	CHECK(edited[1].at("folder") == "Verse");
	CHECK(edited[1].at("parameters").at("") == Json{{"Level", 11}, {"Tone", 5}});
	for (const Json& snapshot : edited)
		CHECK(!(snapshot.at("name") == "Drums" && snapshot.value("folder", "") == "Chorus"));

	// Export Setup and Import Setup keep both folders for each name.
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "Rack.xml").u8string();
	rack.run("midiDevice.export", {{"path", path}});
	const Json read = rack.run("midiDevice.readSetup", {{"path", path}}).at("devices").at(0).at("snapshots");
	REQUIRE(read.size() == edited.size());
	for (size_t i = 0; i < read.size(); ++i)
	{
		CHECK(read[i].at("name") == edited[i].at("name"));
		CHECK(read[i].value("folder", "") == edited[i].value("folder", ""));
		CHECK(read[i].at("parameters") == edited[i].at("parameters"));
	}
	rack.run("midiDevice.remove", {{"name", "Rack"}});
	rack.run("midiDevice.import", {{"path", path}});
	const Json imported = snapshots();
	REQUIRE(imported.size() == edited.size());
	for (size_t i = 0; i < imported.size(); ++i)
	{
		CHECK(imported[i].at("name") == edited[i].at("name"));
		CHECK(imported[i].value("folder", "") == edited[i].value("folder", ""));
		CHECK(imported[i].at("parameters") == edited[i].at("parameters"));
	}
	set("Level", 0);
	recall("Drums", "Verse");
	CHECK(value("Level") == 11);

	// Removing Verse / Drums leaves the same-named snapshots in the other folders.
	Json remaining = Json::array();
	for (const Json& snapshot : imported)
		if (!(snapshot.at("name") == "Drums" && snapshot.value("folder", "") == "Verse"))
			remaining.push_back(snapshot);
	const Json afterRemove = rack.set({{"snapshots", remaining}}).at("snapshots");
	REQUIRE(afterRemove.size() == 3);
	set("Level", 0);
	recall("Drums", "");
	CHECK(value("Level") == 6);
	CHECK_THAT(rack.reject("midiDevice.recallSnapshot", {{"device", "Rack"}, {"name", "Drums"}, {"folder", "Verse"}}),
		ContainsSubstring("top level"));
}

TEST_CASE("MIDI device panels belong to nodes of the device", "[integration]")
{
	Rack rack;
	const Json nodes = tutorialNodes();
	const Json panel = {{"name", "Main"}, {"node", "Drums"}, {"controls", Json::array()}};
	const Json rootPanel = {{"name", "Top"}, {"controls", Json::array()}};
	const Json messages = Json::array({tutorialMessage()});
	const Json device = rack.set({{"nodes", nodes}, {"sysexMessages", messages}, {"panels", {panel, rootPanel}}});
	CHECK(device.at("panels")[0].at("node") == "Drums");
	CHECK(!device.at("panels")[1].contains("node"));
	// A node that the device doesn't have is refused, also when the nodes go later.
	CHECK_THAT(rack.refused({{"nodes", nodes}, {"sysexMessages", messages},
				   {"panels", {{{"name", "Main"}, {"node", "Other"}, {"controls", Json::array()}}}}}),
		ContainsSubstring("Main of Rack is assigned to node Other"));
	CHECK_THAT(rack.refused({{"nodes", Json::array({nodes[0]})}}),
		ContainsSubstring("Main of Rack is assigned to node Drums"));
	// Export Setup and Import Setup carry the node.
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "Rack.xml").u8string();
	rack.run("midiDevice.export", {{"path", path}});
	const Json read = rack.run("midiDevice.readSetup", {{"path", path}}).at("devices").at(0);
	CHECK(read.at("panels") == device.at("panels"));
	rack.run("midiDevice.remove", {{"name", "Rack"}});
	rack.run("midiDevice.import", {{"path", path}});
	CHECK(rack.set(Json::object()).at("panels") == device.at("panels"));
}

TEST_CASE("a panel embeds a panel of a node below its own as a subpanel", "[integration]")
{
	Rack rack;
	const Json nodes = tutorialNodes();
	const Json messages = Json::array({tutorialMessage()});
	const Json kick = {{"name", "Kick"}, {"node", "Drums/Kick"}, {"channel", 3}, {"width", 120}, {"height", 80},
		{"controls", Json::array({{{"name", "Level"}, {"controller", 7}, {"max", 100}, {"x", 8}, {"y", 8}}})}};
	const Json mixer = {{"name", "Mixer"}, {"node", "Drums"},
		{"controls", Json::array({{{"name", "Kick"}, {"kind", "subpanel"}, {"panel", "Kick"}, {"x", 16}, {"y", 24}}})}};
	// A panel of the device itself may embed the panel of a node, whose own subpanels follow.
	const Json top = {
		{"name", "Top"}, {"controls", Json::array({{{"name", "Mixer"}, {"kind", "subpanel"}, {"panel", "Mixer"}}})}};
	const Json device = rack.set({{"nodes", nodes}, {"sysexMessages", messages}, {"panels", {kick, mixer, top}}});
	// A subpanel keeps the panel it embeds and its place, and nothing of its own.
	const Json& subpanel = device.at("panels")[1].at("controls")[0];
	CHECK(subpanel.at("kind") == "subpanel");
	CHECK(subpanel.at("panel") == "Kick");
	CHECK(!subpanel.contains("node"));
	CHECK(subpanel.at("x") == 16);
	CHECK(subpanel.at("y") == 24);

	// It has no value of its own, and the embedded panel's control sends on the embedded panel.
	CHECK(rack.run("midiDevice.panelValues", {{"device", "Rack"}}).at("panels") ==
		Json{{"Kick", {{"Level", 0}}}, {"Mixer", Json::object()}, {"Top", Json::object()}});
	CHECK_THAT(rack.reject("midiDevice.sendControl",
				   {{"device", "Rack"}, {"panel", "Mixer"}, {"control", "Kick"}, {"value", 1}}),
		ContainsSubstring("sends nothing"));
	CHECK(rack.run("midiDevice.sendControl",
			  {{"device", "Rack"}, {"panel", "Kick"}, {"control", "Level"}, {"value", 42}}) == Json{{"sent", true}});
	CHECK(rack.take(1) == Bytes{{0xB2, 7, 42}});

	// A panel the device doesn't have, a panel of the same node or of one above, a subpanel without a panel, and a
	// subpanel with a controller or a size of its own are refused, as is a panel on a control that isn't one.
	const auto refused = [&](const Json& control)
	{
		return rack.refused({{"nodes", nodes}, {"sysexMessages", messages},
			{"panels", {kick, {{"name", "Mixer"}, {"node", "Drums"}, {"controls", Json::array({control})}}, top}}});
	};
	CHECK_THAT(refused({{"name", "Kick"}, {"kind", "subpanel"}, {"panel", "Other"}}),
		ContainsSubstring(
			"the subpanel Kick of the panel Mixer of Rack embeds the panel Other, which Rack doesn't have"));
	CHECK_THAT(refused({{"name", "Kick"}, {"kind", "subpanel"}, {"panel", "Top"}}),
		ContainsSubstring("embeds the panel Top of the device itself, which is not below the panel's node Drums"));
	CHECK_THAT(refused({{"name", "Kick"}, {"kind", "subpanel"}, {"panel", "Mixer"}}),
		ContainsSubstring("embeds the panel Mixer of node Drums, which is not below the panel's node Drums"));
	CHECK_THAT(refused({{"name", "Kick"}, {"kind", "subpanel"}}),
		ContainsSubstring("the subpanel Kick of the panel Mixer of Rack needs the panel that it embeds"));
	CHECK_THAT(refused({{"name", "Kick"}, {"kind", "subpanel"}, {"panel", "Kick"}, {"controller", 1}}),
		ContainsSubstring("is only the panel it embeds and its place"));
	CHECK_THAT(refused({{"name", "Kick"}, {"kind", "subpanel"}, {"panel", "Kick"}, {"width", 20}}),
		ContainsSubstring("is only the panel it embeds and its place"));
	CHECK_THAT(refused({{"name", "Kick"}, {"controller", 1}, {"panel", "Kick"}}),
		ContainsSubstring("names a panel, which only a subpanel embeds"));
	// The schema of a subpanel's panel is a string of at least one character: a number and an empty name are refused
	// before the panels are checked at all.
	CHECK_THAT(refused({{"name", "Kick"}, {"kind", "subpanel"}, {"panel", 3}}),
		ContainsSubstring("parameters.panels[1].controls[0].panel must be string"));
	CHECK_THAT(refused({{"name", "Kick"}, {"kind", "subpanel"}, {"panel", ""}}),
		ContainsSubstring("parameters.panels[1].controls[0].panel must be at least 1 character"));

	// Export Setup and Import Setup carry a subpanel.
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "Rack.xml").u8string();
	rack.run("midiDevice.export", {{"path", path}});
	const Json read = rack.run("midiDevice.readSetup", {{"path", path}}).at("devices").at(0);
	CHECK(read.at("panels") == device.at("panels"));
	rack.run("midiDevice.remove", {{"name", "Rack"}});
	rack.run("midiDevice.import", {{"path", path}});
	CHECK(rack.set(Json::object()).at("panels") == device.at("panels"));
}

TEST_CASE("a panel of a node belongs to the nodes that share its parameters, each with its own values", "[integration]")
{
	Rack rack;
	// The reference's identical channels (MIDI Devices p. 19): channels 2 and 3 have channel 1's parameters, with a
	// channel and values of their own, so one panel of channel 1 is every channel's.
	const Json nodes = {
		{{"path", ""},
			{"parameters", {{{"name", "Master"}, {"controller", 11}}, {{"name", "Mode"}, {"controller", 12}}}}},
		{{"path", "Ch 1"}, {"channel", 1},
			{"parameters",
				{{{"name", "Volume"}, {"controller", 7}}, {{"name", "Pan"}, {"controller", 10}, {"default", 64}}}}},
		{{"path", "Ch 2"}, {"channel", 2}, {"sameAs", "Ch 1"}}, {{"path", "Ch 3"}, {"channel", 3}, {"sameAs", "Ch 1"}},
		{{"path", "Drums"}, {"channel", 10}, {"parameters", {{{"name", "Level"}, {"controller", 7}}}}}};
	// The Edit Panel window writes the node of the parameter that a control is assigned to (midi-panel-editor.rml),
	// which is the panel's own node for a parameter of a channel.
	const Json channel = {{"name", "Channel"}, {"node", "Ch 1"}, {"channel", 1},
		{"controls",
			{{{"name", "Volume"}, {"parameter", "Volume"}, {"node", "Ch 1"}},
				{{"name", "Pan"}, {"parameter", "Pan"}, {"node", "Ch 1"}}, {{"name", "Cutoff"}, {"controller", 74}},
				{{"name", "Mode"}, {"parameter", "Mode"}}}}};
	// A panel of the device itself embeds that one once per channel (MIDI Devices p. 20): each subpanel names the
	// node whose channel it shows, and one that names none shows the node of the panel that it embeds. Its control
	// without a node of its own is one of the device's own parameters, as it was before panels had views.
	const Json mixer = {{"name", "Mixer"},
		{"controls",
			{{{"name", "Ch 1"}, {"kind", "subpanel"}, {"panel", "Channel"}},
				{{"name", "Ch 2"}, {"kind", "subpanel"}, {"panel", "Channel"}, {"node", "Ch 2"}},
				{{"name", "Ch 3"}, {"kind", "subpanel"}, {"panel", "Channel"}, {"node", "Ch 3"}},
				{{"name", "Master"}, {"parameter", "Master"}}}}};
	const Json device = rack.set({{"nodes", nodes}, {"panels", {channel, mixer}}});
	REQUIRE(device.at("panels")[1].at("controls")[1].at("node") == "Ch 2");
	CHECK(!device.at("panels")[1].at("controls")[3].contains("node"));

	// Every view of the channel panel has its own values, which start at the parameters' defaults.
	const auto shown = [&](const std::string& node)
	{
		Json parameters = {{"device", "Rack"}};
		if (!node.empty())
			parameters["node"] = node;
		return rack.run("midiDevice.panelValues", parameters).at("panels");
	};
	const Json defaults = Json{{"Volume", 0}, {"Pan", 64}, {"Cutoff", 0}, {"Mode", 0}};
	CHECK(shown("") == Json{{"Channel", defaults}, {"Mixer", {{"Master", 0}}}});
	CHECK(shown("Ch 1") == Json{{"Channel", defaults}, {"Mixer", {{"Master", 0}}}});
	CHECK(shown("Ch 2") == Json{{"Channel", defaults}, {"Mixer", {{"Master", 0}}}});

	// A move on a shared panel sends on the channel of the node whose view it is, and keeps that view's value: the
	// channels' faders work independently.
	const auto move = [&](const std::string& control, int value, const std::string& node)
	{
		Json parameters = {{"device", "Rack"}, {"panel", "Channel"}, {"control", control}, {"value", value}};
		if (!node.empty())
			parameters["node"] = node;
		return parameters;
	};
	CHECK(rack.run("midiDevice.sendControl", move("Volume", 100, "Ch 2")) == Json{{"sent", true}});
	CHECK(rack.take(1) == Bytes{{0xB1, 7, 100}});
	CHECK(shown("Ch 2").at("Channel") == Json{{"Volume", 100}, {"Pan", 64}, {"Cutoff", 0}, {"Mode", 0}});
	CHECK(shown("Ch 1").at("Channel") == defaults);
	CHECK(shown("Ch 3").at("Channel") == defaults);
	CHECK(gnubase::test::waitForEvent(rack.client, "midiDevice.controlChanged") ==
		Json{{"device", "Rack"}, {"panel", "Channel"}, {"control", "Volume"}, {"value", 100}, {"node", "Ch 2"}});
	// A control with a controller of its own, which a parameter doesn't move, is each view's too.
	CHECK(rack.run("midiDevice.sendControl", move("Cutoff", 3, "Ch 3")) == Json{{"sent", true}});
	CHECK(rack.take(1) == Bytes{{0xB2, 74, 3}});
	CHECK(shown("Ch 3").at("Channel") == Json{{"Volume", 0}, {"Pan", 64}, {"Cutoff", 3}, {"Mode", 0}});
	CHECK(shown("Ch 2").at("Channel").at("Cutoff") == 0);
	// Without a node, the panel's own node's view is meant, as a panel of one node has always been.
	CHECK(rack.run("midiDevice.sendControl", move("Volume", 20, "")) == Json{{"sent", true}});
	CHECK(rack.take(1) == Bytes{{0xB0, 7, 20}});
	CHECK(shown("").at("Channel").at("Volume") == 20);
	CHECK(shown("Ch 2").at("Channel").at("Volume") == 100);

	// A control without a node of its own on a node's panel is one of the device's own parameters, as a panel saved
	// before panels had views has it: the device's set takes it and the control sends on the device's channel, every
	// view of the panel showing its value.
	CHECK(rack.run("midiDevice.sendControl", move("Mode", 5, "Ch 2")) == Json{{"sent", true}});
	CHECK(rack.take(1) == Bytes{{0xB0, 12, 5}});
	CHECK(shown("Ch 1").at("Channel").at("Mode") == 5);
	CHECK(shown("Ch 2").at("Channel").at("Mode") == 5);
	CHECK(shown("").at("Channel").at("Volume") == 20); // its own moves stay its own

	// A panel of the device itself belongs to no node, so a move on it is one view and one event, and a node that
	// shares nothing with it is refused rather than sent on its channel (MIDI Devices pp. 19-20).
	const auto master = [&](int value, const std::string& node)
	{
		Json parameters = {{"device", "Rack"}, {"panel", "Mixer"}, {"control", "Master"}, {"value", value}};
		if (!node.empty())
			parameters["node"] = node;
		return parameters;
	};
	CHECK_THAT(rack.reject("midiDevice.sendControl", master(1, "Drums")),
		ContainsSubstring("the panel Mixer of Rack is not shown for node Drums"));
	while (
		gnubase::test::waitForEvent(rack.client, "midiDevice.controlChanged", nullptr, std::chrono::milliseconds(100)))
	{
	} // whatever the moves above announced
	CHECK(rack.run("midiDevice.sendControl", master(7, "")) == Json{{"sent", true}});
	CHECK(rack.take(1) == Bytes{{0xB0, 11, 7}});
	CHECK(shown("").at("Mixer") == Json{{"Master", 7}});
	CHECK(gnubase::test::waitForEvent(rack.client, "midiDevice.controlChanged") ==
		Json{{"device", "Rack"}, {"panel", "Mixer"}, {"control", "Master"}, {"value", 7}});
	CHECK(!gnubase::test::waitForEvent(
		rack.client, "midiDevice.controlChanged", nullptr, std::chrono::milliseconds(100)));

	// A node that the device doesn't have, and one that doesn't share the panel's node, are refused.
	CHECK_THAT(
		rack.reject("midiDevice.sendControl", move("Volume", 1, "Other")), ContainsSubstring("Rack has no node Other"));
	CHECK_THAT(rack.reject("midiDevice.sendControl", move("Volume", 1, "Drums")),
		ContainsSubstring("the panel Channel of Rack is not shown for node Drums"));
	CHECK_THAT(rack.reject("midiDevice.panelValues", {{"device", "Rack"}, {"node", "Other"}}),
		ContainsSubstring("Rack has no node Other"));

	// A subpanel shows the panel of a node that shares its own node, below its own panel's, and nothing else.
	const auto refused = [&](const Json& control)
	{
		return rack.refused(
			{{"nodes", nodes}, {"panels", {channel, {{"name", "Mixer"}, {"controls", Json::array({control})}}}}});
	};
	CHECK_THAT(refused({{"name", "Ch 2"}, {"kind", "subpanel"}, {"panel", "Channel"}, {"node", "Drums"}}),
		ContainsSubstring("the subpanel Ch 2 of the panel Mixer of Rack embeds the panel Channel, whose node Ch 1 is "
						  "not shared with node Drums"));
	CHECK_THAT(refused({{"name", "Ch 2"}, {"kind", "subpanel"}, {"panel", "Channel"}, {"node", "Other"}}),
		ContainsSubstring("Rack has no node Other"));
	CHECK_THAT(refused({{"name", "Ch 2"}, {"kind", "subpanel"}, {"panel", "Mixer"}, {"node", "Ch 2"}}),
		ContainsSubstring("embeds the panel Mixer of the device itself, which is not below"));

	// Export Setup and Import Setup carry each subpanel's node.
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "Rack.xml").u8string();
	rack.run("midiDevice.export", {{"path", path}});
	const Json read = rack.run("midiDevice.readSetup", {{"path", path}}).at("devices").at(0);
	CHECK(read.at("panels") == device.at("panels"));
	rack.run("midiDevice.remove", {{"name", "Rack"}});
	rack.run("midiDevice.import", {{"path", path}});
	CHECK(rack.set(Json::object()).at("panels") == device.at("panels"));
}

namespace
{
	// A PNG of one pixel, as a writer of PNGs makes it: its signature, its header, its data and its end.
	const std::vector<uint8_t>& pngPicture()
	{
		static const std::vector<uint8_t> png = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D,
			0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00, 0x00, 0x1F,
			0x15, 0xC4, 0x89, 0x00, 0x00, 0x00, 0x0A, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9C, 0x63, 0x00, 0x01, 0x00, 0x00,
			0x05, 0x00, 0x01, 0x0D, 0x0A, 0x2D, 0xB4, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60,
			0x82};
		return png;
	}

	// A BMP as Windows writes one, 24 bits per pixel, its rows padded to four bytes.
	std::vector<uint8_t> bmpPicture(int width, int height)
	{
		const size_t row = ((static_cast<size_t>(width) * 3) + 3) / 4 * 4;
		const size_t size = 54 + (row * static_cast<size_t>(height));
		std::vector<uint8_t> bytes(size, 0);
		const auto put = [&bytes](size_t at, size_t value, size_t count)
		{
			for (size_t i = 0; i < count; ++i)
				bytes[at + i] = static_cast<uint8_t>((value >> (8 * i)) & 0xFF);
		};
		bytes[0] = 'B';
		bytes[1] = 'M';
		put(2, size, 4);
		put(10, 54, 4);
		put(14, 40, 4);
		put(18, static_cast<size_t>(width), 4);
		put(22, static_cast<size_t>(height), 4);
		put(26, 1, 2);
		put(28, 24, 2);
		put(34, row * static_cast<size_t>(height), 4);
		return bytes;
	}

	// The picture's bytes in file, as a picture editor on the user's disk would have them.
	std::string writePicture(const std::filesystem::path& file, const std::vector<uint8_t>& bytes)
	{
		std::ofstream out(file, std::ios::binary | std::ios::trunc);
		out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
		out.close();
		return file.u8string();
	}

	// How many files a folder has.
	long long files(const std::filesystem::path& folder)
	{
		std::error_code error;
		return std::distance(std::filesystem::directory_iterator(folder, error), std::filesystem::directory_iterator());
	}

	std::string contents(const std::filesystem::path& file)
	{
		std::ifstream in(file, std::ios::binary);
		return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
	}
}

TEST_CASE("the pictures of the device panels are kept once, under the name that their bytes have", "[integration]")
{
	const gnubase::test::TempDir settings;
	Rack rack(std::make_unique<gnubase::midi::DummyBackend>(), settings.path());
	const gnubase::test::TempDir dir;
	const std::filesystem::path folder = settings.path() / "MIDI Device Bitmaps";

	// A PNG is copied in under the name of its bytes, and the file's own name comes back to show.
	const Json png =
		rack.run("midiDevice.importBitmap", {{"path", writePicture(dir.path() / "Panel.png", pngPicture())}});
	CHECK(png.at("name") == "Panel.png");
	const auto pngFile = png.at("file").get<std::string>();
	CHECK(pngFile.size() == 20); // sixteen hexadecimal digits and ".png"
	CHECK(pngFile.substr(16) == ".png");
	CHECK(std::filesystem::file_size(folder / pngFile) == pngPicture().size());
	// The same picture again, from a file of another name: the same name, and the folder keeps it once.
	const Json copy =
		rack.run("midiDevice.importBitmap", {{"path", writePicture(dir.path() / "Copy.png", pngPicture())}});
	CHECK(copy.at("file") == pngFile);
	CHECK(copy.at("name") == "Copy.png");
	CHECK(files(folder) == 1);
	// A BMP gets its own name, with its format's extension.
	const Json bitmap =
		rack.run("midiDevice.importBitmap", {{"path", writePicture(dir.path() / "Keys.bmp", bmpPicture(2, 2))}});
	CHECK(bitmap.at("file").get<std::string>().substr(16) == ".bmp");
	CHECK(files(folder) == 2);

	// What it refuses, and nothing of that reaches the folder: another format, a file that isn't a picture, one
	// that is too large, and a file that isn't there.
	const std::vector<uint8_t> psd{'8', 'B', 'P', 'S', 0, 1, 0, 0, 0, 0, 0, 0};
	CHECK_THAT(rack.reject("midiDevice.importBitmap", {{"path", writePicture(dir.path() / "Keys.psd", psd)}}),
		ContainsSubstring("isn't a PNG or BMP picture"));
	CHECK_THAT(rack.reject("midiDevice.importBitmap", {{"path", writePicture(dir.path() / "Notes.txt", {'h', 'i'})}}),
		ContainsSubstring("isn't a PNG or BMP picture"));
	CHECK_THAT(rack.reject("midiDevice.importBitmap",
				   {{"path", writePicture(dir.path() / "Huge.png", std::vector<uint8_t>((4 * 1024 * 1024) + 1, 0))}}),
		ContainsSubstring("larger than a panel's picture may be"));
	CHECK_THAT(rack.reject("midiDevice.importBitmap", {{"path", (dir.path() / "None.png").u8string()}}),
		ContainsSubstring("can't read"));
	// A picture of Windows 2's 12 byte header, whose 16 bit sides this code would read as one 32 bit one, and one
	// whose height is 0x80000000, which negating an int would overflow: both are refused.
	std::vector<uint8_t> windows2 = bmpPicture(2, 2);
	windows2[14] = 12;
	CHECK_THAT(rack.reject("midiDevice.importBitmap", {{"path", writePicture(dir.path() / "Windows2.bmp", windows2)}}),
		ContainsSubstring("isn't a PNG or BMP picture"));
	std::vector<uint8_t> topDown = bmpPicture(2, 2);
	topDown[22] = 0;
	topDown[25] = 0x80; // the height, 22 to 25, is 0x80000000: -2147483648, its rows counted from the top
	CHECK_THAT(rack.reject("midiDevice.importBitmap", {{"path", writePicture(dir.path() / "TopDown.bmp", topDown)}}),
		ContainsSubstring("isn't a PNG or BMP picture"));
	CHECK(files(folder) == 2);

	// The list has the folder and each picture, by the name that a panel shows it by, its own file name while no
	// panel uses it, and back to that once no panel does. A file of another name in the folder is the user's: the
	// list goes by the names that the imports give, and leaves it out without reading it.
	writePicture(folder / "My picture.png", pngPicture());
	writePicture(folder / "John's.bmp", bmpPicture(2, 2));
	CHECK(files(folder) == 4);
	const Json listed = rack.run("midiDevice.bitmaps", Json::object());
	CHECK(listed.at("folder") == folder.generic_u8string());
	REQUIRE(listed.at("bitmaps").size() == 2);
	CHECK(listed.at("bitmaps")[0].at("file") == bitmap.at("file"));
	CHECK(listed.at("bitmaps")[0].at("name") == bitmap.at("file"));
	CHECK(listed.at("bitmaps")[1].at("file") == pngFile);
	CHECK(listed.at("bitmaps")[1].at("name") == pngFile);
	rack.set({{"panels",
		{Json{{"name", "Main"}, {"bitmap", pngFile}, {"bitmapName", "Panel.png"}, {"controls", Json::array()}}}}});
	CHECK(rack.run("midiDevice.bitmaps", {{"device", "Rack"}}).at("bitmaps")[1].at("name") == "Panel.png");
	rack.set({{"panels", Json::array()}});
	CHECK(rack.run("midiDevice.bitmaps", {{"device", "Rack"}}).at("bitmaps")[1].at("name") == pngFile);
}

TEST_CASE("Import Setup stores the pictures of the devices that it installs, and of those only", "[integration]")
{
	const gnubase::test::TempDir settings;
	Rack rack(std::make_unique<gnubase::midi::DummyBackend>(), settings.path());
	const gnubase::test::TempDir dir;
	const std::filesystem::path folder = settings.path() / "MIDI Device Bitmaps";
	// Two devices, each with a panel that has a picture of its own.
	rack.run("midiDevice.install", {{"name", "Keys"}});
	const Json first =
		rack.run("midiDevice.importBitmap", {{"path", writePicture(dir.path() / "Main.png", pngPicture())}});
	const Json second =
		rack.run("midiDevice.importBitmap", {{"path", writePicture(dir.path() / "Other.bmp", bmpPicture(2, 2))}});
	rack.set({{"panels",
		{Json{{"name", "Main"}, {"bitmap", first.at("file")}, {"bitmapName", "Main.png"},
			{"controls", Json::array()}}}}});
	rack.run("midiDevice.set",
		{{"name", "Keys"}, {"banks", Json::array()},
			{"panels",
				{Json{{"name", "Keys"}, {"bitmap", second.at("file")}, {"bitmapName", "Other.bmp"},
					{"controls", Json::array()}}}}});
	const std::string setup = (dir.path() / "Both.xml").u8string();
	rack.run("midiDevice.export", {{"path", setup}});

	// Another user installs the one device: the picture of the other stays out of the folder, also when the file
	// is taken back out and the import is refused for a name that is installed already.
	const gnubase::test::TempDir otherSettings;
	Rack other(std::make_unique<gnubase::midi::DummyBackend>(), otherSettings.path());
	other.run("midiDevice.remove", {{"name", "Rack"}});
	const std::filesystem::path otherFolder = otherSettings.path() / "MIDI Device Bitmaps";
	const Json installed = other.run("midiDevice.import", {{"path", setup}, {"devices", {"Rack"}}});
	REQUIRE(installed.at("devices").size() == 1);
	CHECK(installed.at("devices")[0].at("name") == "Rack");
	CHECK(std::filesystem::exists(otherFolder / first.at("file").get<std::string>()));
	CHECK(!std::filesystem::exists(otherFolder / second.at("file").get<std::string>()));
	std::filesystem::remove(otherFolder / first.at("file").get<std::string>());
	CHECK_THAT(other.reject("midiDevice.import", {{"path", setup}, {"devices", {"Rack"}}}),
		ContainsSubstring("there is already a MIDI device"));
	CHECK(files(otherFolder) == 0); // a refused import copies nothing

	// A picture that an import refuses is refused in a setup too, before either device is installed: its height is
	// 0x80000000, which negating an int would overflow. The setup carries it from the pictures' folder.
	std::vector<uint8_t> topDown = bmpPicture(2, 2);
	topDown[22] = 0;
	topDown[25] = 0x80;
	const std::string name = "fedcba9876543210.bmp";
	writePicture(folder / name, topDown);
	rack.set({{"panels",
		{Json{{"name", "Main"}, {"bitmap", name}, {"bitmapName", "TopDown.bmp"}, {"controls", Json::array()}}}}});
	const std::string odd = (dir.path() / "TopDown.xml").u8string();
	rack.run("midiDevice.export", {{"path", odd}});
	CHECK(contents(std::filesystem::u8path(odd)).find("<Bitmap file=\"" + name + "\">") != std::string::npos);
	const gnubase::test::TempDir thirdSettings;
	Rack third(std::make_unique<gnubase::midi::DummyBackend>(), thirdSettings.path());
	CHECK_THAT(third.reject("midiDevice.import", {{"path", odd}}),
		ContainsSubstring("isn't a PNG or BMP picture that Kuhbeat reads"));
	CHECK(files(thirdSettings.path() / "MIDI Device Bitmaps") == 0);
}

TEST_CASE("Import Setup installs no device when there is no settings folder to keep its pictures in", "[integration]")
{
	const gnubase::test::TempDir settings;
	Rack rack(std::make_unique<gnubase::midi::DummyBackend>(), settings.path());
	const gnubase::test::TempDir dir;
	rack.run("midiDevice.install", {{"name", "Keys"}});
	const Json picture =
		rack.run("midiDevice.importBitmap", {{"path", writePicture(dir.path() / "Keys.png", pngPicture())}});
	rack.run("midiDevice.set",
		{{"name", "Keys"}, {"banks", Json::array()},
			{"panels",
				{Json{{"name", "Keys"}, {"bitmap", picture.at("file")}, {"bitmapName", "Keys.png"},
					{"controls", Json::array()}}}}});
	const std::string setup = (dir.path() / "Keys.xml").u8string();
	rack.run("midiDevice.export", {{"path", setup}});

	// An engine without a settings folder has nowhere to keep the picture of the setup's device: it says so
	// before it installs any, rather than installing them and then refusing the picture.
	Rack folderless;
	const auto devices = [&folderless]
	{ return folderless.run("settings.get", {{"key", "midi.devices"}}).at("value"); };
	CHECK(devices().size() == 1); // the Rack that the engine installs itself
	CHECK_THAT(folderless.reject("midiDevice.import", {{"path", setup}}),
		ContainsSubstring("there is no settings folder to keep the pictures of the setup in"));
	CHECK(!devices().contains("Keys"));
	CHECK(devices().size() == 1);
}

TEST_CASE("a panel's picture is its background, and Export Setup carries it", "[integration]")
{
	const gnubase::test::TempDir settings;
	Rack rack(std::make_unique<gnubase::midi::DummyBackend>(), settings.path());
	const gnubase::test::TempDir dir;
	const Json picture =
		rack.run("midiDevice.importBitmap", {{"path", writePicture(dir.path() / "Panel.png", pngPicture())}});
	const auto file = picture.at("file").get<std::string>();
	const std::filesystem::path folder = settings.path() / "MIDI Device Bitmaps";

	// A panel takes the picture by the name that the import returns, with the file's name to show.
	Json main = {{"name", "Main"}, {"bitmap", file}, {"bitmapName", "Panel.png"}, {"controls", Json::array()}};
	CHECK(rack.set({{"panels", {main}}}).at("panels")[0].at("bitmapName") == "Panel.png");
	// What it refuses: a picture's name with a folder part of any kind, and a name without a picture.
	const auto refusedPanel = [&rack](const Json& panel) { return rack.refused({{"panels", {panel}}}); };
	Json withPath = main;
	withPath["bitmap"] = dir.path().u8string() + "/Panel.png";
	CHECK_THAT(refusedPanel(withPath), ContainsSubstring("isn't a plain file name"));
	Json above = main;
	above["bitmap"] = "../Panel.png";
	CHECK_THAT(refusedPanel(above), ContainsSubstring("isn't a plain file name"));
	Json named = main;
	named.erase("bitmap");
	CHECK_THAT(refusedPanel(named), ContainsSubstring("has a picture's name but no picture"));

	// Export Setup writes the picture once, though two panels use it, as base64.
	Json second = main;
	second["name"] = "Second";
	rack.set({{"panels", {main, second}}});
	const std::string setup = (dir.path() / "Rack.xml").u8string();
	rack.run("midiDevice.export", {{"path", setup}});
	const std::string xml = contents(std::filesystem::u8path(setup));
	CHECK(xml.find("<Bitmap file=\"" + file + "\">") != std::string::npos);
	CHECK(xml.find("<Bitmap ") == xml.rfind("<Bitmap "));
	// Import Setup writes it into the pictures' folder of another user, and keeps what is there already.
	const gnubase::test::TempDir otherSettings;
	Rack other(std::make_unique<gnubase::midi::DummyBackend>(), otherSettings.path());
	other.run("midiDevice.remove", {{"name", "Rack"}});
	const Json unused =
		other.run("midiDevice.importBitmap", {{"path", writePicture(dir.path() / "Unused.bmp", bmpPicture(4, 4))}});
	other.run("midiDevice.import", {{"path", setup}});
	CHECK(std::filesystem::exists(otherSettings.path() / "MIDI Device Bitmaps" / file));
	CHECK(std::filesystem::exists(otherSettings.path() / "MIDI Device Bitmaps" / unused.at("file").get<std::string>()));
	const Json imported = other.set(Json::object());
	REQUIRE(imported.at("panels").size() == 2);
	CHECK(imported.at("panels")[0].at("bitmap") == file);
	CHECK(imported.at("panels")[0].at("bitmapName") == "Panel.png");

	// A picture that the folder doesn't have is left out of the setup, and its panel shows an empty background
	// there: the panel keeps the name, and importing the setup works all the same.
	std::filesystem::remove(folder / file);
	const std::string without = (dir.path() / "Without.xml").u8string();
	rack.run("midiDevice.export", {{"path", without}});
	CHECK(contents(std::filesystem::u8path(without)).find("<Bitmap ") == std::string::npos);
	const gnubase::test::TempDir thirdSettings;
	Rack third(std::make_unique<gnubase::midi::DummyBackend>(), thirdSettings.path());
	third.run("midiDevice.remove", {{"name", "Rack"}});
	third.run("midiDevice.import", {{"path", without}});
	CHECK(third.set(Json::object()).at("panels")[0].at("bitmap") == file);
	CHECK(third.set(Json::object()).at("panels")[0].at("bitmapName") == "Panel.png");
	CHECK(files(thirdSettings.path() / "MIDI Device Bitmaps") == 0);

	// A picture of a setup is checked as an import checks it: named plainly, base64, a picture that GNUBase reads,
	// and named as its bytes say.
	const auto withPicture = [&dir](const std::string& name, const std::string& pictureElement)
	{
		const std::filesystem::path file = dir.path() / name;
		std::ofstream out(file, std::ios::trunc);
		out << "<MidiDevices><Device name=\"Rack\"/>" << pictureElement << "</MidiDevices>";
		out.close();
		return file.u8string();
	};
	CHECK_THAT(rack.reject("midiDevice.import",
				   {{"path", withPicture("Path.xml", "<Bitmap file=\"../Panel.png\">AAAA</Bitmap>")}}),
		ContainsSubstring("isn't named by a plain file name"));
	CHECK_THAT(rack.reject("midiDevice.import",
				   {{"path", withPicture("Garbage.xml", "<Bitmap file=\"" + file + "\">AAAA</Bitmap>")}}),
		ContainsSubstring("isn't a PNG or BMP picture"));
	CHECK_THAT(rack.reject("midiDevice.import",
				   {{"path",
					   withPicture("Other.xml",
						   "<Bitmap file=\"0000000000000000.png\">iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAACklE"
						   "QVR4nGMAAQAABQABDQottAAAAABJRU5ErkJggg==</Bitmap>")}}),
		ContainsSubstring("doesn't have the name that its bytes give it"));
}
