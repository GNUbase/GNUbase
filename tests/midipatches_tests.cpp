// SPDX-License-Identifier: GPL-3.0-or-later
// MIDI devices and patch banks (#136, docs/features/midi-devices.md): installed devices with their patches, and a
// MIDI track's program and bank, which reach its instrument as bank select and program change.
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace gnubase::engine;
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

	// A MIDI track routed to an instrument track that plays the note probe, on the dummy device.
	struct PatchTrack
	{
		PatchTrack() : engine(gnubase::audio::makeBackends())
		{
			run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
			const Json instrument = run(client, "track.add", {{"type", "instrument"}}).at("channel");
			run(client, "channel.set", {{"channel", instrument.at("id")}, {"instrument", "noteProbe"}});
			channel = run(client, "track.add", {{"type", "midi"}}).at("channel").at("id").get<uint64_t>();
			run(client, "channel.set", {{"channel", channel}, {"output", instrument.at("id")}});
			run(client, "midi.capture", {{"start", true}});
		}

		Json set(Json parameters)
		{
			parameters["channel"] = channel;
			return run(client, "channel.set", std::move(parameters)).at("channel");
		}

		// The MIDI 1.0 bytes the instrument got in the next frames, optionally checking the receiving channel too.
		std::vector<std::vector<int>> played(int frames = 64, std::optional<ObjectId> destination = std::nullopt)
		{
			run(client, "audio.render", {{"frames", frames}});
			std::vector<std::vector<int>> bytes;
			const Json capture = run(client, "midi.capture");
			for (const Json& captured : capture.at("captured"))
			{
				if (destination)
					CHECK(captured.at("channel") == *destination);
				bytes.push_back(captured.at("bytes").get<std::vector<int>>());
			}
			return bytes;
		}

		Engine engine;
		Client client{engine};
		uint64_t channel = 0;
	};

	using Bytes = std::vector<std::vector<int>>;
}

TEST_CASE("MIDI devices are installed from the GM template or empty, and removed", "[unit]")
{
	Engine engine;
	Client client(engine);
	CHECK(run(client, "settings.get", {{"key", "midi.devices"}}).at("value") == Json::object());

	const Json gm = run(client, "midiDevice.install", {{"name", "Sound Module"}, {"template", "gm"}}).at("device");
	CHECK(gm.at("name") == "Sound Module");
	const Json& banks = gm.at("banks");
	REQUIRE(banks.size() == 1);
	CHECK(banks[0].at("name") == "GM");
	const Json& patches = banks[0].at("patches");
	REQUIRE(patches.size() == 128);
	CHECK(patches[0] == Json{{"name", "Acoustic Grand Piano"}, {"folder", "Piano"}, {"program", 0}});
	CHECK(patches[4].at("name") == "Electric Piano 1");
	CHECK(patches[127] == Json{{"name", "Gunshot"}, {"folder", "Sound Effects"}, {"program", 127}});

	const Json empty = run(client, "midiDevice.install", {{"name", "My Synth"}}).at("device");
	CHECK(empty == Json{{"name", "My Synth"}, {"banks", Json::array()}});
	const Json devices = run(client, "settings.get", {{"key", "midi.devices"}}).at("value");
	CHECK(devices.size() == 2);
	CHECK(devices.at("Sound Module").at("banks") == banks);

	CHECK_THAT(reject(client, "midiDevice.install", {{"name", "My Synth"}}), ContainsSubstring("already"));
	CHECK_THAT(reject(client, "midiDevice.install", {{"name", ""}}), ContainsSubstring("name"));
	run(client, "midiDevice.remove", {{"name", "My Synth"}});
	CHECK_THAT(reject(client, "midiDevice.remove", {{"name", "My Synth"}}), ContainsSubstring("no MIDI device"));
	CHECK(run(client, "settings.get", {{"key", "midi.devices"}}).at("value").size() == 1);

	// Patches are user settings: settings.set edits them, a broken patch is refused.
	Json edited = devices;
	edited.at("Sound Module").at("banks")[0].at("patches")[0].at("name") = "My Piano";
	run(client, "settings.set", {{"key", "midi.devices"}, {"value", edited}});
	Json broken = devices;
	broken.at("Sound Module").at("banks")[0].at("patches")[0].at("program") = 128;
	CHECK(!client.call("settings.set", {{"key", "midi.devices"}, {"value", broken}}).ok());
	edited.at("Sound Module").at("banks")[0].at("patches")[0]["bank"] = g_maxBank;
	run(client, "settings.set", {{"key", "midi.devices"}, {"value", edited}});
	edited.at("Sound Module").at("banks")[0].at("patches")[0]["bank"] = g_maxBank + 1;
	CHECK(!client.call("settings.set", {{"key", "midi.devices"}, {"value", edited}}).ok());
}

TEST_CASE("MIDI device banks are replaced through the engine without changing other devices", "[unit]")
{
	Engine engine;
	Client client(engine);
	run(client, "midiDevice.install", {{"name", "Synth"}});
	const Json other = run(client, "midiDevice.install", {{"name", "Other"}, {"template", "gm"}}).at("device");
	// Folders that New Folder made are kept even while they are empty, nested ones with / in their paths.
	const Json banks = {{{"name", "Custom"}, {"patches", Json::array()}, {"folders", {"Keys", "Keys/Pianos"}}}};
	CHECK(run(client, "midiDevice.set", {{"name", "Synth"}, {"banks", banks}}).at("device") ==
		Json{{"name", "Synth"}, {"banks", banks}});
	CHECK(!client.call("midiDevice.set", {{"name", "Missing"}, {"banks", banks}}).ok());
	CHECK(!client.call("midiDevice.set", {{"name", "Synth"}, {"banks", {{{"name", "Broken"}}}}}).ok());
	CHECK(!client
			.call("midiDevice.set",
				{{"name", "Synth"}, {"banks", {{{"name", "Broken"}, {"patches", Json::array()}, {"folders", {1}}}}}})
			.ok());
	CHECK(run(client, "settings.get", {{"key", "midi.devices"}}).at("value").at("Synth").at("banks") == banks);
	run(client, "midiDevice.set", {{"name", "Synth"}, {"banks", Json::array()}});
	const Json devices = run(client, "settings.get", {{"key", "midi.devices"}}).at("value");
	CHECK(devices.at("Synth").at("banks").empty());
	CHECK(devices.at("Other").at("banks") == other.at("banks"));
}

TEST_CASE("a MIDI device's Bank Assignment picks a bank for MIDI channels, and drops banks that go", "[unit]")
{
	// Reference manual pp. 1109, 1111: with several banks, a MIDI channel can use one of them.
	Engine engine;
	Client client(engine);
	run(client, "midiDevice.install", {{"name", "Synth"}});
	const Json banks = {
		{{"name", "Patches"}, {"patches", Json::array()}}, {{"name", "Drums"}, {"patches", Json::array()}}};
	const Json assignment = {{"10", 1}, {"1", 0}};
	CHECK(run(client, "midiDevice.set", {{"name", "Synth"}, {"banks", banks}, {"bankAssignment", assignment}})
			  .at("device") == Json{{"name", "Synth"}, {"banks", banks}, {"bankAssignment", assignment}});
	const auto device = [&] { return run(client, "settings.get", {{"key", "midi.devices"}}).at("value").at("Synth"); };
	CHECK(device().at("bankAssignment") == assignment);
	CHECK_THAT(
		client.call("midiDevice.set", {{"name", "Synth"}, {"banks", banks}, {"bankAssignment", {{"2", 2}}}}).error,
		ContainsSubstring("bank"));
	CHECK(!client.call("midiDevice.set", {{"name", "Synth"}, {"banks", banks}, {"bankAssignment", {{"17", 0}}}}).ok());
	// Banks set without an assignment keep it, but not for banks that are gone.
	run(client, "midiDevice.set", {{"name", "Synth"}, {"banks", Json::array({banks[0]})}});
	CHECK(device().at("bankAssignment") == Json{{"1", 0}});
	run(client, "midiDevice.set", {{"name", "Synth"}, {"banks", banks}, {"bankAssignment", Json::object()}});
	CHECK(!device().contains("bankAssignment"));
}

TEST_CASE("Export Setup writes the MIDI devices into a file, which Import Setup installs all or some of", "[unit]")
{
	// Reference manual pp. 1110, 1115: the setup is an XML file, and the user chooses the devices to import.
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "Setup.xml").u8string();
	const Json banks = {{{"name", "Patches"},
							{"patches",
								{{{"name", "Piano & <Strings>"}, {"program", 0}, {"bank", 300}, {"folder", "Keys"}},
									{{"name", "Lead"}, {"program", 127}}}}},
		{{"name", "Drums"}, {"patches", {{{"name", "Kit"}, {"program", 8}}}}, {"folders", {"Kits", "Kits/Rock"}}}};
	// Device panels, reference manual p. 1115: their size and their controls' places in dp, and a background.
	const Json panels = {
		{{"name", "Filter <A>"}, {"channel", 3}, {"width", 352}, {"height", 200},
			{"controls",
				{{{"name", "Back"}, {"kind", "background"}, {"x", 0}, {"y", 0}, {"width", 352}, {"height", 200},
					 {"color", "#204060"}},
					{{"name", "Cutoff"}, {"controller", 74}, {"x", 8}, {"y", 12}, {"width", 48}, {"height", 64}},
					{{"name", "Hold"}, {"kind", "switch"}, {"controller", 64}, {"min", 0}, {"max", 127},
						{"default", 127}}}}},
		{{"name", "Empty"}, {"controls", Json::array()}}};
	Json devices;
	{
		Engine engine;
		Client client(engine);
		run(client, "midiDevice.install", {{"name", "Sound Module"}, {"template", "gm"}});
		run(client, "midiDevice.install", {{"name", "Synth \"X\""}});
		run(client, "midiDevice.set",
			{{"name", "Synth \"X\""}, {"banks", banks}, {"bankAssignment", {{"10", 1}}}, {"panels", panels}});
		run(client, "midiDevice.export", {{"path", path}});
		devices = run(client, "settings.get", {{"key", "midi.devices"}}).at("value");
	}

	Engine engine;
	Client client(engine);
	const auto installed = [&] { return run(client, "settings.get", {{"key", "midi.devices"}}).at("value"); };
	// Reading the file lists its devices and installs none.
	const Json read = run(client, "midiDevice.readSetup", {{"path", path}}).at("devices");
	REQUIRE(read.size() == 2);
	CHECK(read[0] == Json{{"name", "Sound Module"}, {"banks", devices.at("Sound Module").at("banks")}});
	CHECK(read[1] ==
		Json{{"name", "Synth \"X\""}, {"banks", banks}, {"bankAssignment", {{"10", 1}}}, {"panels", panels}});
	CHECK(installed().empty());

	// The devices chosen, all of them without a choice; a name that is taken or not in the file is refused, and then
	// none is installed.
	CHECK(run(client, "midiDevice.import", {{"path", path}, {"devices", {"Synth \"X\""}}}).at("devices") ==
		Json::array({read[1]}));
	CHECK(installed() == Json{{"Synth \"X\"", devices.at("Synth \"X\"")}});
	CHECK_THAT(reject(client, "midiDevice.import", {{"path", path}}), ContainsSubstring("already"));
	CHECK_THAT(reject(client, "midiDevice.import", {{"path", path}, {"devices", {"Sound Module", "Other"}}}),
		ContainsSubstring("Other"));
	CHECK(installed().size() == 1);
	run(client, "midiDevice.remove", {{"name", "Synth \"X\""}});
	CHECK(run(client, "midiDevice.import", {{"path", path}}).at("devices").size() == 2);
	CHECK(installed() == devices);

	// A file that is missing, isn't a setup or has a broken patch is refused.
	CHECK_THAT(reject(client, "midiDevice.readSetup", {{"path", (dir.path() / "Missing.xml").u8string()}}),
		ContainsSubstring("can't"));
	const auto refused = [&](const std::string& text)
	{
		const std::string file = (dir.path() / "Broken.xml").u8string();
		std::ofstream(std::filesystem::u8path(file), std::ios::binary) << text;
		return reject(client, "midiDevice.import", {{"path", file}});
	};
	CHECK_THAT(refused("<DrumMap/>"), ContainsSubstring("MIDI device setup"));
	CHECK_THAT(refused(R"(<MidiDevices><Device name="A"><Bank name="B"><Patch name="P" program="128"/></Bank></Device>)"
					   "</MidiDevices>"),
		ContainsSubstring("program"));
	CHECK_THAT(
		refused(R"(<MidiDevices><Device name="A"/><Device name="A"/></MidiDevices>)"), ContainsSubstring("twice"));
	CHECK_THAT(refused(R"(<MidiDevices><Device name="A"><Bank name="B"><Patch name="P" program="1.5"/></Bank></Device>)"
					   "</MidiDevices>"),
		ContainsSubstring("the program of patch P of A, 1.5, isn't a whole number"));
	CHECK_THAT(
		refused(R"(<MidiDevices><Device name="A"><BankAssignment channel="10" bank="x"/></Device></MidiDevices>)"),
		ContainsSubstring("the bank of MIDI channel 10 of A, x, isn't a whole number"));
	CHECK_THAT(refused(R"(<MidiDevices><Device name="A"><Bank name="B"/><BankAssignment channel="10" bank="1"/>)"
					   "</Device></MidiDevices>"),
		ContainsSubstring("bank it doesn't have"));
	CHECK_THAT(refused("<MidiDevices><Device/></MidiDevices>"), ContainsSubstring("no name"));
	CHECK_THAT(refused(R"(<MidiDevices><Device name="A"><Panel name="P"><Control name="C" controller="128"/></Panel>)"
					   "</Device></MidiDevices>"),
		ContainsSubstring("controller"));
	CHECK_THAT(
		refused(R"(<MidiDevices><Device name="A"><Panel name="P"><Control name="C" controller="7" min="9" max="5"/>)"
				"</Panel></Device></MidiDevices>"),
		ContainsSubstring("min <= default <= max"));
	CHECK_THAT(refused(R"(<MidiDevices><Device name="A"><Panel name="P" width="0"/></Device></MidiDevices>)"),
		ContainsSubstring("width"));
	CHECK_THAT(refused(R"(<MidiDevices><Device name="A"><Panel name="P"><Control name="C" controller="7" x="-1"/>)"
					   "</Panel></Device></MidiDevices>"),
		ContainsSubstring("x"));
	CHECK_THAT(
		refused(R"(<MidiDevices><Device name="A"><Panel name="P"><Control name="B" kind="background" color="blue"/>)"
				"</Panel></Device></MidiDevices>"),
		ContainsSubstring("must match"));
	CHECK(installed() == devices);
}

TEST_CASE("loading ignores program and bank on channels without a MIDI track", "[unit]")
{
	Engine engine;
	Client client(engine);
	for (const char* type : {"midi", "instrument", "rackInstrument", "audio", "group"})
		run(client, "track.add", {{"type", type}});
	Json saved = run(client, "project.get");
	for (Json& channel : saved.at("channels"))
	{
		channel["program"] = 5;
		channel["bank"] = 300;
	}
	const Project loaded = projectFromJson(saved);
	for (const auto& [id, channel] : loaded.channels)
	{
		const bool midi = loaded.trackById.at(channel.track).type == TrackType::Midi;
		CHECK(channel.program == (midi ? std::optional<int>(5) : std::nullopt));
		CHECK(channel.bank == (midi ? std::optional<int>(300) : std::nullopt));
	}
	// An instrument channel has them while it plays an external instrument (#1867), set up here or not.
	for (Json& channel : saved.at("channels"))
		channel["instrument"] = "externalInstrument:Synth";
	for (const auto& [id, channel] : projectFromJson(saved).channels)
	{
		const TrackType type = loaded.trackById.at(channel.track).type;
		const bool patched =
			type == TrackType::Midi || type == TrackType::Instrument || type == TrackType::RackInstrument;
		CHECK(channel.program == (patched ? std::optional<int>(5) : std::nullopt));
		CHECK(channel.bank == (patched ? std::optional<int>(300) : std::nullopt));
	}
	// A dangling track doesn't make a MIDI channel either.
	saved.at("channels")[0]["track"] = 0;
	const Project orphan = projectFromJson(saved);
	CHECK(!orphan.channels.at(saved.at("channels")[0].at("id").get<ObjectId>()).program);
	CHECK(!orphan.channels.at(saved.at("channels")[0].at("id").get<ObjectId>()).bank);
}

TEST_CASE("a MIDI track's program, bank and device are set, undone and saved", "[integration]")
{
	PatchTrack track;
	const Json fresh = run(track.client, "project.get").at("channels")[1];
	CHECK(fresh.at("program").is_null());
	CHECK(fresh.at("bank").is_null());
	CHECK(fresh.at("device") == "");

	const Json set = track.set({{"program", 5}, {"bank", 300}, {"device", "Sound Module"}});
	CHECK(set.at("program") == 5);
	CHECK(set.at("bank") == 300);
	CHECK(set.at("device") == "Sound Module");
	CHECK_THAT(reject(track.client, "channel.set", {{"channel", track.channel}, {"program", 128}}),
		ContainsSubstring("program"));
	CHECK_THAT(
		reject(track.client, "channel.set", {{"channel", track.channel}, {"bank", 16384}}), ContainsSubstring("bank"));
	const Json instrument = run(track.client, "project.get").at("channels")[0];
	CHECK_THAT(reject(track.client, "channel.set", {{"channel", instrument.at("id")}, {"program", 1}}),
		ContainsSubstring("only MIDI channels"));

	const Json before = run(track.client, "project.get");
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "patches.dawproject").u8string();
	run(track.client, "project.save", {{"path", file}});
	run(track.client, "project.new");
	run(track.client, "project.load", {{"path", file}});
	CHECK(run(track.client, "project.get").at("channels") == before.at("channels"));

	track.set({{"program", nullptr}, {"bank", nullptr}});
	run(track.client, "history.undo");
	CHECK(run(track.client, "project.get").at("channels")[1].at("program") == 5);
}

TEST_CASE("a patch selected for a MIDI track reaches its instrument as bank select and program change", "[integration]")
{
	PatchTrack track;
	CHECK(track.played().empty());

	// Selected while stopped: sent at once, bank select MSB and LSB before the program change, on MIDI channel 1.
	track.set({{"program", 5}, {"bank", 300}});
	CHECK(track.played() == Bytes{{0xB0, 0, 2}, {0xB0, 32, 44}, {0xC0, 5}});
	CHECK(track.played().empty());

	// Again where playback starts, so the instrument has it wherever playback begins.
	run(track.client, "transport.play");
	CHECK(track.played() == Bytes{{0xB0, 0, 2}, {0xB0, 32, 44}, {0xC0, 5}});
	CHECK(track.played().empty());
	run(track.client, "transport.stop");
	track.played();

	// Without a bank, the program change alone; without a program, nothing.
	track.set({{"bank", nullptr}, {"program", 0}});
	CHECK(track.played() == Bytes{{0xC0, 0}});
	track.set({{"program", nullptr}, {"bank", 2}});
	CHECK(track.played().empty());

	// A device's patch: its program and bank, as the inspector sends them.
	run(track.client, "midiDevice.install", {{"name", "Sound Module"}, {"template", "gm"}});
	track.set({{"device", "Sound Module"}, {"program", 4}, {"bank", nullptr}});
	CHECK(track.played() == Bytes{{0xC0, 4}});
}

TEST_CASE("other changes of a MIDI track's channel don't send its patch again", "[integration]")
{
	PatchTrack track;
	track.set({{"program", 5}, {"bank", 300}});
	track.played();

	// Stopped: the new MIDI volume alone.
	track.set({{"midiVolume", 90}});
	CHECK(track.played() == Bytes{{0xB0, 7, 90}});

	// Playing: the patch where playback starts, then the new MIDI volume alone, so a program change a part has played
	// stays.
	run(track.client, "transport.play");
	CHECK(track.played() == Bytes{{0xB0, 0, 2}, {0xB0, 32, 44}, {0xC0, 5}, {0xB0, 7, 90}});
	track.set({{"midiVolume", 100}});
	CHECK(track.played() == Bytes{{0xB0, 7, 100}});

	// A new program goes out at once, with the controllers after it.
	track.set({{"program", 6}});
	CHECK(track.played() == Bytes{{0xB0, 0, 2}, {0xB0, 32, 44}, {0xC0, 6}, {0xB0, 7, 100}});
}

TEST_CASE("stopping keeps a MIDI part's patch and controllers unless the cursor moves", "[integration]")
{
	PatchTrack track;
	track.set({{"program", 5}, {"bank", 300}, {"midiVolume", 90}, {"midiPan", 20}});
	track.played();
	const Json trackId = run(track.client, "project.get").at("channels")[1].at("track");
	const Json part = run(track.client, "midiPart.add", {{"track", trackId}, {"position", 0}, {"length", 1720320}})
						  .at("part")
						  .at("id");
	run(track.client, "controller.add",
		{{"part", part},
			{"controllers",
				{{{"position", 107520}, {"type", "program"}, {"number", 10}},
					{{"position", 107520}, {"number", 7}, {"value", 1.0}},
					{{"position", 107520}, {"number", 10}, {"value", 1.0}}}}});
	run(track.client, "transport.play");
	CHECK(track.played(4096) ==
		Bytes{{0xB0, 0, 2}, {0xB0, 32, 44}, {0xC0, 5}, {0xB0, 7, 90}, {0xB0, 10, 20}, {0xC0, 10}, {0xB0, 7, 127},
			{0xB0, 10, 127}});
	SECTION("stop at the playback cursor")
	{
		run(track.client, "transport.stop");
		CHECK(track.played().empty()); // midi.capture: no bank select, program, volume or pan
		CHECK(track.played().empty());
	}
	SECTION("stop returns to the start")
	{
		run(track.client, "transport.set", {{"returnToStart", true}});
		run(track.client, "transport.stop");
		CHECK(track.played() == Bytes{{0xB0, 0, 2}, {0xB0, 32, 44}, {0xC0, 5}, {0xB0, 7, 90}, {0xB0, 10, 20}});
	}
}

TEST_CASE("rerouting a MIDI track sends its patch and controllers to the new instrument", "[integration]")
{
	PatchTrack track;
	track.set({{"program", 5}, {"bank", 300}, {"midiVolume", 90}, {"midiPan", 20}});
	track.played();
	SECTION("while playing")
	{
		run(track.client, "transport.play");
		track.played();
	}
	SECTION("while stopped")
	{
	}
	const Json instrument = run(track.client, "track.add", {{"type", "instrument"}}).at("channel").at("id");
	run(track.client, "channel.set", {{"channel", instrument}, {"instrument", "noteProbe"}});
	track.played();
	track.set({{"output", instrument}});
	CHECK(track.played(64, instrument.get<ObjectId>()) ==
		Bytes{{0xB0, 0, 2}, {0xB0, 32, 44}, {0xC0, 5}, {0xB0, 7, 90}, {0xB0, 10, 20}});
	CHECK(track.played().empty());
	// Returning to the first instrument sends them again there too.
	const ObjectId first = run(track.client, "project.get").at("channels")[0].at("id").get<ObjectId>();
	track.set({{"output", first}});
	CHECK(track.played(64, first) == Bytes{{0xB0, 0, 2}, {0xB0, 32, 44}, {0xC0, 5}, {0xB0, 7, 90}, {0xB0, 10, 20}});
}

TEST_CASE("a MIDI track's patch, MIDI volume and pan go out on its MIDI channel", "[integration]")
{
	PatchTrack track;
	CHECK(run(track.client, "project.get").at("channels")[1].at("midiChannel").is_null());
	const Json set =
		track.set({{"midiChannel", 4}, {"program", 5}, {"bank", 300}, {"midiVolume", 90}, {"midiPan", 20}});
	CHECK(set.at("midiChannel") == 4);
	CHECK(track.played() == Bytes{{0xB4, 0, 2}, {0xB4, 32, 44}, {0xC4, 5}, {0xB4, 7, 90}, {0xB4, 10, 20}});
	CHECK(track.played().empty());

	// On another channel they go out again, there: Any plays them on channel 1.
	track.set({{"midiChannel", nullptr}});
	CHECK(track.played() == Bytes{{0xB0, 0, 2}, {0xB0, 32, 44}, {0xC0, 5}, {0xB0, 7, 90}, {0xB0, 10, 20}});
	track.set({{"midiChannel", 15}});
	CHECK(track.played() == Bytes{{0xBF, 0, 2}, {0xBF, 32, 44}, {0xCF, 5}, {0xBF, 7, 90}, {0xBF, 10, 20}});

	// Automation of CC 7 plays on its channel too, as automationLane.targets offers it on channel 1, and overrides its
	// MIDI volume.
	const Json added = run(track.client, "automationLane.add",
		{{"track", run(track.client, "project.get").at("channels")[1].at("track")},
			{"target", {{"type", "controller"}, {"number", 7}, {"channel", 0}}}});
	run(track.client, "automationPoint.add",
		{{"lane", added.at("lane").at("id")}, {"points", {{{"position", 0}, {"value", 1.0}}}}});
	run(track.client, "transport.play");
	const Bytes playing = track.played();
	CHECK(std::count(playing.begin(), playing.end(), std::vector<int>{0xBF, 7, 127}) == 1);
	CHECK(std::count(playing.begin(), playing.end(), std::vector<int>{0xBF, 7, 90}) == 0);
	CHECK(std::count(playing.begin(), playing.end(), std::vector<int>{0xB0, 7, 127}) == 0);
	run(track.client, "transport.stop");

	CHECK_THAT(reject(track.client, "channel.set", {{"channel", track.channel}, {"midiChannel", 16}}),
		ContainsSubstring("midiChannel"));
	const Json instrument = run(track.client, "project.get").at("channels")[0];
	CHECK_THAT(reject(track.client, "channel.set", {{"channel", instrument.at("id")}, {"midiChannel", 1}}),
		ContainsSubstring("only MIDI channels"));

	// Saved with the project, and undone.
	const Json before = run(track.client, "project.get");
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "channel.dawproject").u8string();
	run(track.client, "project.save", {{"path", file}});
	run(track.client, "project.new");
	run(track.client, "project.load", {{"path", file}});
	CHECK(run(track.client, "project.get").at("channels") == before.at("channels"));
	track.set({{"midiChannel", 3}});
	run(track.client, "history.undo");
	CHECK(run(track.client, "project.get").at("channels")[1].at("midiChannel") == 15);
}

TEST_CASE(
	"a MIDI track's channel plays its parts', input and automation events on it, and Any keeps theirs", "[integration]")
{
	PatchTrack track;
	constexpr int64_t quarter = 1720320; // ticks
	const Json trackId = run(track.client, "project.get").at("channels")[1].at("track");
	const Json part = run(track.client, "midiPart.add", {{"track", trackId}, {"position", 0}, {"length", 4 * quarter}})
						  .at("part")
						  .at("id");
	run(track.client, "note.add",
		{{"part", part},
			{"notes", {{{"position", 0}, {"length", quarter}, {"pitch", 60}, {"velocity", 0.8}, {"channel", 5}}}}});
	run(track.client, "controller.add",
		{{"part", part},
			{"controllers",
				{{{"position", 0}, {"number", 1}, {"value", 1.0}, {"channel", 5}},
					{{"position", 0}, {"type", "pitchBend"}, {"value", 1.0}, {"channel", 7}}}}});
	// Automation of CC 11 at 127, pitch bend all the way down and channel pressure at 127, on channel 1.
	for (const auto& [target, value] : {std::pair{Json{{"type", "controller"}, {"number", 11}, {"channel", 0}}, 1.0},
			 std::pair{Json{{"type", "pitchBend"}, {"channel", 0}}, 0.0},
			 std::pair{Json{{"type", "channelPressure"}, {"channel", 0}}, 1.0}})
	{
		const Json lane = run(track.client, "automationLane.add", {{"track", trackId}, {"target", target}});
		run(track.client, "automationPoint.add",
			{{"lane", lane.at("lane").at("id")}, {"points", {{{"position", 0}, {"value", value}}}}});
	}
	// The status and first data byte of what the instrument got from the start of playback.
	const auto played = [&track]
	{
		run(track.client, "transport.locate", {{"position", 0}});
		track.played();
		run(track.client, "transport.play");
		Bytes heads;
		for (const std::vector<int>& bytes : track.played())
			heads.push_back({bytes[0], bytes[1]});
		run(track.client, "transport.stop");
		track.played();
		std::sort(heads.begin(), heads.end());
		return heads;
	};

	// Any: each event on its own channel, the automation on channel 1 (reference manual p. 351).
	CHECK(played() == Bytes{{0x95, 60}, {0xB0, 11}, {0xB5, 1}, {0xD0, 127}, {0xE0, 0}, {0xE7, 127}});

	// A channel: everything on it.
	track.set({{"midiChannel", 2}});
	CHECK(played() == Bytes{{0x92, 60}, {0xB2, 1}, {0xB2, 11}, {0xD2, 127}, {0xE2, 0}, {0xE2, 127}});

	// What the track's input plays, also on it, as the transport stands: notes, controllers, pitch bend, pressure and
	// program changes.
	track.set({{"monitor", true}});
	track.played();
	run(track.client, "midi.inject",
		{{"channel", track.channel},
			{"messages",
				{{{"position", 0}, {"bytes", {0x94, 64, 100}}}, {{"position", 0}, {"bytes", {0xB6, 74, 10}}},
					{{"position", 0}, {"bytes", {0xE6, 0, 64}}}, {{"position", 0}, {"bytes", {0xD6, 50}}},
					{{"position", 0}, {"bytes", {0xC6, 7}}}}}});
	CHECK(track.played() == Bytes{{0x92, 64, 100}, {0xB2, 74, 10}, {0xE2, 0, 64}, {0xD2, 50}, {0xC2, 7}});
	run(track.client, "midi.inject",
		{{"channel", track.channel}, {"messages", {{{"position", 0}, {"bytes", {0x84, 64, 0}}}}}});
	CHECK(track.played() == Bytes{{0x82, 64, 0}});
	// A key held while the channel changes: its note-off ends the note its note-on played, the next note plays on the
	// new channel.
	run(track.client, "midi.inject",
		{{"channel", track.channel}, {"messages", {{{"position", 0}, {"bytes", {0x94, 65, 100}}}}}});
	CHECK(track.played() == Bytes{{0x92, 65, 100}});
	track.set({{"midiChannel", 3}});
	track.played();
	run(track.client, "midi.inject",
		{{"channel", track.channel},
			{"messages",
				{{{"position", 0}, {"bytes", {0x84, 65, 0}}}, {{"position", 0}, {"bytes", {0x94, 66, 100}}}}}});
	CHECK(track.played() == Bytes{{0x82, 65, 0}, {0x93, 66, 100}});
	track.set({{"midiChannel", nullptr}});
	track.played();
	run(track.client, "midi.inject",
		{{"channel", track.channel}, {"messages", {{{"position", 0}, {"bytes", {0x94, 64, 100}}}}}});
	CHECK(track.played() == Bytes{{0x94, 64, 100}});
	track.set({{"monitor", false}});

	// A drum sound's own channel wins; one on Any plays on the track's.
	const Json gm = run(track.client, "project.get").at("drumMaps").at(0).at("id");
	const Json map = run(track.client, "drumMap.add", {{"copy", gm}, {"track", trackId}}).at("map").at("id");
	run(track.client, "drumMap.set", {{"map", map}, {"sounds", {{{"pitch", 60}, {"channel", nullptr}}}}});
	run(track.client, "note.add",
		{{"part", part}, {"notes", {{{"position", 0}, {"length", quarter}, {"pitch", 36}, {"velocity", 0.8}}}}});
	track.set({{"midiChannel", 2}});
	const Bytes drums = played();
	CHECK(std::count(drums.begin(), drums.end(), std::vector<int>{0x92, 60}) == 1);
	CHECK(std::count(drums.begin(), drums.end(), std::vector<int>{0x99, 36}) == 1);
}

TEST_CASE("a MIDI track's channel plays its sound slots' output events, and a slot's own channel wins", "[integration]")
{
	PatchTrack track;
	constexpr int64_t quarter = 1720320; // ticks
	const Json trackId = run(track.client, "project.get").at("channels")[1].at("track");
	// Arco, the default slot, switches with the key C0 (24); Staccato with controller 32 at 64, back to 0 when it
	// ends; Pizzicato with the key C#0 on its own channel 7.
	const Json map = run(track.client, "articulationMap.add",
		{{"name", "Strings"}, {"groups", {"Technique", "Length"}},
			{"articulations",
				{{{"name", "Pizzicato"}, {"type", "direction"}, {"group", 0}},
					{{"name", "Staccato"}, {"type", "attribute"}, {"group", 1}}}},
			{"slots",
				{{{"name", "Arco"}, {"trigger", 36},
					 {"outputs", {{{"status", "note"}, {"data1", 24}, {"data2", 100}}}}},
					{{"name", "Staccato"}, {"articulations", {"Staccato"}}, {"trigger", 38},
						{"outputs",
							{{{"status", "controller"}, {"data1", 32}, {"data2", 64}},
								{{"status", "controller"}, {"data1", 32}, {"data2", 0}, {"off", true}}}}},
					{{"name", "Pizzicato"}, {"articulations", {"Pizzicato"}}, {"trigger", 37}, {"channel", 6},
						{"outputs", {{{"status", "note"}, {"data1", 25}, {"data2", 100}}}}}}}})
						 .at("map")
						 .at("id");
	run(track.client, "track.set", {{"track", trackId}, {"articulationMap", map}});
	track.set({{"midiChannel", 4}});
	// The status and first data byte of each message.
	const auto heads = [](const Bytes& played)
	{
		Bytes result;
		for (const std::vector<int>& bytes : played)
			result.push_back({bytes[0], bytes[1]});
		return result;
	};

	SECTION("in playback")
	{
		const Json part = run(track.client, "midiPart.add", {{"track", trackId}, {"position", 0}, {"length", quarter}})
							  .at("part")
							  .at("id");
		const auto note = [&](int64_t position, int pitch, Json articulations)
		{
			run(track.client, "note.add",
				{{"part", part},
					{"notes",
						{{{"position", position}, {"length", quarter / 32}, {"pitch", pitch}, {"velocity", 0.8},
							{"articulations", std::move(articulations)}}}}});
		};
		note(0, 60, Json::array());           // Arco
		note(quarter / 16, 61, {"Staccato"}); // Staccato
		note(quarter / 8, 62, Json::array()); // Pizzicato from the direction
		run(track.client, "controller.add",
			{{"part", part},
				{"controllers",
					{{{"position", quarter / 8}, {"type", "articulation"}, {"articulation", "Pizzicato"}}}}});
		run(track.client, "transport.play");
		const Bytes played = heads(track.played(4096));
		run(track.client, "transport.stop");
		const auto count = [&played](const std::vector<int>& head)
		{ return std::count(played.begin(), played.end(), head); };
		CHECK(count({0x94, 24}) == 1); // Arco's key switch on the track's channel
		CHECK(count({0x94, 60}) == 1);
		CHECK(count({0xB4, 32}) == 2); // Staccato's on and off events there too
		CHECK(count({0x94, 61}) == 1);
		CHECK(count({0x96, 25}) == 1); // Pizzicato's on its own channel
		CHECK(count({0x96, 62}) == 1);
		CHECK(count({0x90, 24}) + count({0xB0, 32}) + count({0x90, 60}) == 0);
	}
	SECTION("from triggers played into the track")
	{
		track.set({{"monitor", true}});
		track.played();
		const auto play = [&](const Bytes& messages)
		{
			Json injected = Json::array();
			for (const std::vector<int>& bytes : messages)
				injected.push_back({{"position", 0}, {"bytes", bytes}});
			run(track.client, "midi.inject", {{"channel", track.channel}, {"messages", injected}});
			return heads(track.played());
		};
		// D1 on channel 2 selects Staccato: controller 32 at 64 on the track's channel, as the notes after it.
		CHECK(play({{0x91, 38, 100}, {0x81, 38, 0}, {0x91, 60, 100}, {0x81, 60, 0}}) ==
			Bytes{{0xB4, 32}, {0x94, 60}, {0x84, 60}});
		// C#1 selects Pizzicato: Staccato's off event on the track's channel, the key switch C#0 and the notes on the
		// slot's own channel.
		CHECK(play({{0x91, 37, 100}, {0x81, 37, 0}, {0x91, 60, 100}, {0x81, 60, 0}}) ==
			Bytes{{0xB4, 32}, {0x96, 25}, {0x86, 25}, {0x96, 60}, {0x86, 60}});
		// A slot with a channel of its own stays there: another channel of the track sends nothing.
		track.set({{"midiChannel", 3}});
		CHECK(track.played().empty());
		track.set({{"midiChannel", 4}});
		CHECK(track.played().empty());
		// C1 selects Arco: its key switch C0 on the track's channel.
		CHECK(play({{0x91, 36, 100}, {0x81, 36, 0}}) == Bytes{{0x94, 24}, {0x84, 24}});

		// D1 selects Staccato again, then the track goes to channel 3: Staccato's off event on channel 5, where its on
		// event went, and its on event on channel 3, as the track's patch goes out again there. D1 again sends
		// nothing, the notes play on channel 3.
		CHECK(play({{0x91, 38, 100}, {0x81, 38, 0}}) == Bytes{{0xB4, 32}});
		track.set({{"midiChannel", 2}});
		const Bytes moved = track.played();
		CHECK(moved == Bytes{{0xB4, 32, 0}, {0xB2, 32, 64}});
		// Back to Any: its off event on channel 3, its on event on the channel of the trigger that selected it, 2.
		track.set({{"midiChannel", nullptr}});
		CHECK(track.played() == Bytes{{0xB2, 32, 0}, {0xB1, 32, 64}});
		track.set({{"midiChannel", 2}});
		CHECK(track.played() == Bytes{{0xB1, 32, 0}, {0xB2, 32, 64}});
		CHECK(play({{0x91, 38, 100}, {0x81, 38, 0}, {0x91, 60, 100}, {0x81, 60, 0}}) == Bytes{{0x92, 60}, {0x82, 60}});

		// Without latch the default slot comes back on the track's channel where the trigger key is released, not on
		// the trigger's: Staccato's off event, then Arco's key switch C0.
		run(track.client, "articulationMap.set", {{"map", map}, {"latch", false}});
		track.played();
		CHECK(play({{0x91, 38, 100}, {0x91, 61, 100}, {0x81, 61, 0}, {0x81, 38, 0}}) ==
			Bytes{{0x92, 61}, {0x82, 61}, {0xB2, 32}, {0x92, 24}, {0x82, 24}});

		// Program change triggers: program 39 selects Staccato on the track's channel; program 10 is no trigger and
		// plays there too.
		run(track.client, "articulationMap.set", {{"map", map}, {"remoteTrigger", "programChange"}});
		track.played();
		CHECK(play({{0xC1, 38}, {0x91, 60, 100}, {0x81, 60, 0}, {0xC1, 9}}) ==
			Bytes{{0xB2, 32}, {0x92, 60}, {0x82, 60}, {0xC2, 9}});
	}
	SECTION("add-on slots played into the track follow its channel")
	{
		// E1 turns the add-on Mute on: controller 33 at 127, back to 0 when it ends (#1718).
		Json slots = run(track.client, "project.get").at("articulationMaps").at(0).at("slots");
		slots.push_back({{"name", "Mute"}, {"addOn", true}, {"articulations", {"Staccato"}}, {"trigger", 40},
			{"outputs",
				{{{"status", "controller"}, {"data1", 33}, {"data2", 127}},
					{{"status", "controller"}, {"data1", 33}, {"data2", 0}, {"off", true}}}}});
		run(track.client, "articulationMap.set", {{"map", map}, {"slots", slots}});
		track.set({{"monitor", true}});
		track.played();
		const auto play = [&](const Bytes& messages)
		{
			Json injected = Json::array();
			for (const std::vector<int>& bytes : messages)
				injected.push_back({{"position", 0}, {"bytes", bytes}});
			run(track.client, "midi.inject", {{"channel", track.channel}, {"messages", injected}});
			return track.played();
		};
		// On the track's channel with the default slot; the track goes to channel 3: off on channel 5, on there.
		CHECK(play({{0x91, 40, 100}, {0x81, 40, 0}}) == Bytes{{0xB4, 33, 127}});
		track.set({{"midiChannel", 2}});
		CHECK(track.played() == Bytes{{0xB4, 33, 0}, {0xB2, 33, 127}});
		// Back to Any: on the channel of the trigger that turned it on, 2.
		track.set({{"midiChannel", nullptr}});
		CHECK(track.played() == Bytes{{0xB2, 33, 0}, {0xB1, 33, 127}});
		track.set({{"midiChannel", 4}});
		CHECK(track.played() == Bytes{{0xB1, 33, 0}, {0xB4, 33, 127}});
		// C#1 selects Pizzicato on its own channel 7: Mute goes there with the notes, and stays there when the track
		// goes to another channel.
		CHECK(heads(play({{0x91, 37, 100}, {0x81, 37, 0}})) == Bytes{{0x96, 25}, {0x86, 25}, {0xB4, 33}, {0xB6, 33}});
		track.set({{"midiChannel", 3}});
		CHECK(track.played().empty());
	}
}

TEST_CASE("a send before the MIDI modifiers gets the notes played into the track on its MIDI channel", "[integration]")
{
	PatchTrack track;
	// The modifiers transpose by an octave, the send's transformer by a semitone.
	track.set({{"midiChannel", 2}, {"monitor", true}, {"modifiers", {{"transpose", 12}}},
		{"midiSends", {{"pre", true}, {"slots", {{{"effect", "transformer"}, {"parameters", {{"value", 1}}}}}}}}});
	track.played();
	run(track.client, "midi.inject",
		{{"channel", track.channel}, {"messages", {{{"position", 0}, {"bytes", {0x94, 64, 100}}}}}});
	Bytes played = track.played();
	std::sort(played.begin(), played.end());
	CHECK(played == Bytes{{0x92, 65, 100}, {0x92, 76, 100}});

	// Through the drum map's input mapping, as the parts' notes there: E3 (64) plays its sound's O-note D2 (50).
	const Json trackId = run(track.client, "project.get").at("channels")[1].at("track");
	const Json gm = run(track.client, "project.get").at("drumMaps").at(0).at("id");
	const Json map = run(track.client, "drumMap.add", {{"copy", gm}, {"track", trackId}}).at("map").at("id");
	run(track.client, "drumMap.set",
		{{"map", map}, {"sounds", {{{"pitch", 64}, {"oNote", 50}, {"channel", nullptr}}}}});
	run(track.client, "midi.inject",
		{{"channel", track.channel}, {"messages", {{{"position", 0}, {"bytes", {0x84, 64, 0}}}}}});
	track.played();
	run(track.client, "midi.inject",
		{{"channel", track.channel}, {"messages", {{{"position", 0}, {"bytes", {0x94, 64, 100}}}}}});
	played = track.played();
	std::sort(played.begin(), played.end());
	CHECK(played == Bytes{{0x92, 51, 100}, {0x92, 62, 100}});
}

TEST_CASE("a send before the MIDI modifiers plays the input through the remote triggers' slot, Live Input and a "
		  "drum sound's own channel",
	"[integration]")
{
	PatchTrack track;
	const Json trackId = run(track.client, "project.get").at("channels")[1].at("track");
	// The modifiers transpose by an octave, the send's transformer by a semitone.
	const auto sends = [&track](bool pre)
	{
		track.set(
			{{"midiSends", {{"pre", pre}, {"slots", {{{"effect", "transformer"}, {"parameters", {{"value", 1}}}}}}}}});
	};
	track.set({{"midiChannel", 2}, {"monitor", true}, {"modifiers", {{"transpose", 12}}}});
	sends(true);
	track.played();
	const auto play = [&track](const Bytes& messages)
	{
		Json injected = Json::array();
		for (const std::vector<int>& bytes : messages)
			injected.push_back({{"position", 0}, {"bytes", bytes}});
		run(track.client, "midi.inject", {{"channel", track.channel}, {"messages", injected}});
		Bytes played = track.played();
		std::sort(played.begin(), played.end());
		return played;
	};

	SECTION("the slot the remote triggers selected")
	{
		// Arco, the default slot, with the key C1 (36); Up with D1 (38), two semitones up at half the velocity on
		// channel 7. Up first has one semitone: the slots changed once, so that the track's count of slot changes
		// isn't the one a new sequencer for the sends starts with, and only taking it over keeps the slot there.
		const Json slots = {{{"name", "Arco"}, {"trigger", 36}},
			{{"name", "Up"}, {"trigger", 38}, {"transpose", 2}, {"velocity", 50}, {"channel", 6}}};
		Json first = slots;
		first[1]["transpose"] = 1;
		const Json map =
			run(track.client, "articulationMap.add", {{"name", "Strings"}, {"slots", first}}).at("map").at("id");
		run(track.client, "track.set", {{"track", trackId}, {"articulationMap", map}});
		run(track.client, "articulationMap.set", {{"map", map}, {"slots", slots}});
		track.played();
		// The trigger reaches neither the track nor the send as a note; the note after it plays Up's transpose,
		// velocity and channel in both.
		CHECK(play({{0x91, 38, 100}, {0x81, 38, 0}, {0x91, 64, 100}}) == Bytes{{0x96, 67, 50}, {0x96, 78, 50}});
		CHECK(play({{0x81, 64, 0}}) == Bytes{{0x86, 67, 0}, {0x86, 78, 0}});
		// Sends before the modifiers that start to play again take the slot selected before.
		sends(false);
		sends(true);
		track.played();
		CHECK(play({{0x91, 64, 100}, {0x81, 64, 0}}) ==
			Bytes{{0x86, 67, 0}, {0x86, 78, 0}, {0x96, 67, 50}, {0x96, 78, 50}});

		// Without latch, sends that start to play while the trigger is held take it as held: its release brings the
		// default slot back in them too, on the track's channel without a transpose.
		run(track.client, "articulationMap.set", {{"map", map}, {"latch", false}});
		track.played();
		CHECK(play({{0x91, 38, 100}}).empty());
		sends(false);
		sends(true);
		track.played();
		CHECK(play({{0x81, 38, 0}, {0x91, 64, 100}, {0x81, 64, 0}}) ==
			Bytes{{0x82, 65, 0}, {0x82, 76, 0}, {0x92, 65, 100}, {0x92, 76, 100}});
	}
	SECTION("Live Input")
	{
		// Following the chord track's chords, D#3 (63) plays E3 (64).
		run(track.client, "chord.add", {{"position", 0}, {"chord", "C"}});
		run(track.client, "chord.follow", {{"track", trackId}, {"liveInput", "chords"}});
		track.played();
		CHECK(play({{0x91, 63, 100}}) == Bytes{{0x92, 65, 100}, {0x92, 76, 100}});
	}
	SECTION("a drum sound's own channel")
	{
		// E3 (64) plays its sound's O-note D2 (50) on the sound's channel 10.
		const Json gm = run(track.client, "project.get").at("drumMaps").at(0).at("id");
		const Json map = run(track.client, "drumMap.add", {{"copy", gm}, {"track", trackId}}).at("map").at("id");
		run(track.client, "drumMap.set", {{"map", map}, {"sounds", {{{"pitch", 64}, {"oNote", 50}, {"channel", 9}}}}});
		track.played();
		CHECK(play({{0x91, 64, 100}}) == Bytes{{0x99, 51, 100}, {0x99, 62, 100}});
	}
}

TEST_CASE("automation lanes of one controller on several channels all play on a MIDI track's channel", "[integration]")
{
	PatchTrack track;
	const Json trackId = run(track.client, "project.get").at("channels")[1].at("track");
	// CC 11 at 127 on channel 1 and at 0 on channel 2, as midi.extractAutomation makes them from a part of both.
	std::vector<Json> lanes;
	for (const auto& [channel, value] : {std::pair{0, 1.0}, std::pair{1, 0.0}})
	{
		const Json lane = run(track.client, "automationLane.add",
			{{"track", trackId}, {"target", {{"type", "controller"}, {"number", 11}, {"channel", channel}}}});
		lanes.push_back(lane.at("lane").at("id"));
		run(track.client, "automationPoint.add",
			{{"lane", lanes.back()}, {"points", {{{"position", 0}, {"value", value}}}}});
	}
	const auto played = [&track](int64_t from)
	{
		run(track.client, "transport.locate", {{"position", from}});
		track.played();
		run(track.client, "transport.play");
		Bytes bytes = track.played();
		run(track.client, "transport.stop");
		track.played();
		std::sort(bytes.begin(), bytes.end());
		return bytes;
	};
	CHECK(played(0) == Bytes{{0xB0, 11, 127}, {0xB1, 11, 0}});
	// On channel 3 both lanes play there, each its own points. Where playback starts only the lane whose latest point
	// lies latest sends its value, as the part's events were chased by position; on a tie the last one.
	track.set({{"midiChannel", 2}});
	CHECK(played(0) == Bytes{{0xB2, 11, 0}});
	run(track.client, "automationPoint.add",
		{{"lane", lanes[0]}, {"points", {{{"position", 1720320}, {"shape", "step"}, {"value", 1.0}}}}});
	CHECK(played(48000) == Bytes{{0xB2, 11, 127}});
}

TEST_CASE("of two lanes of the MIDI volume, the first plays it before its first point and in its gaps, the second "
		  "nothing",
	"[integration]")
{
	PatchTrack track;
	constexpr int64_t frame = 72; // ticks, about one at 48 kHz
	const Json trackId = run(track.client, "project.get").at("channels")[1].at("track");
	track.set({{"midiChannel", 2}, {"midiVolume", 90}});
	// CC 7 from frame 500 at 127 on channel 1 and from frame 1000 at 0 on channel 2, both ending in a gap at frame
	// 2000.
	for (const auto& [channel, from, value] : {std::tuple{0, 500 * frame, 1.0}, std::tuple{1, 1000 * frame, 0.0}})
	{
		const Json lane = run(track.client, "automationLane.add",
			{{"track", trackId}, {"target", {{"type", "controller"}, {"number", 7}, {"channel", channel}}}});
		run(track.client, "automationPoint.add",
			{{"lane", lane.at("lane").at("id")},
				{"points",
					{{{"position", from}, {"shape", "step"}, {"value", value}},
						{{"position", 2000 * frame}, {"shape", "step"}, {"value", value}, {"terminator", true}}}}});
	}
	run(track.client, "transport.locate", {{"position", 0}});
	track.played();
	run(track.client, "transport.play");
	const Bytes played = track.played(4096);
	run(track.client, "transport.stop");
	// At frame 2000 the first lane's gap plays the MIDI volume, the second lane's terminator its 0, which then stands.
	CHECK(played == Bytes{{0xB2, 7, 90}, {0xB2, 7, 127}, {0xB2, 7, 0}, {0xB2, 7, 90}, {0xB2, 7, 0}});

	// A locate past frame 2000 sends that 0 again: both lanes' gaps start there, and on the tie the second one wins.
	run(track.client, "transport.locate", {{"position", 2500}});
	track.played();
	run(track.client, "transport.play");
	CHECK(track.played() == Bytes{{0xB2, 7, 0}});
	run(track.client, "transport.stop");
}

TEST_CASE("lanes of one controller side by side send every point and keep their last value past a gap", "[integration]")
{
	PatchTrack track;
	constexpr int64_t frame = 72; // ticks, about one at 48 kHz
	const Json trackId = run(track.client, "project.get").at("channels")[1].at("track");
	track.set({{"midiChannel", 2}});
	// CC 11 at 100 on channel 1 at frames 0 and 2000, as a part's events that another channel's changed in between;
	// on channel 2 at 20 at frame 1000 and at 40 at frame 3000, which ends in a gap.
	const auto lane = [&](int channel, const Json& points)
	{
		const Json added = run(track.client, "automationLane.add",
			{{"track", trackId}, {"target", {{"type", "controller"}, {"number", 11}, {"channel", channel}}}});
		run(track.client, "automationPoint.add", {{"lane", added.at("lane").at("id")}, {"points", points}});
	};
	const auto point = [](int64_t at, int value, bool terminator = false)
	{ return Json{{"position", at * frame}, {"shape", "step"}, {"value", value / 127.0}, {"terminator", terminator}}; };
	lane(0, {point(0, 100), point(2000, 100)});
	lane(1, {point(1000, 20), point(3000, 40, true)});
	const auto played = [&track](int64_t from, int frames)
	{
		run(track.client, "transport.locate", {{"position", from}});
		track.played();
		run(track.client, "transport.play");
		const Bytes bytes = track.played(frames);
		run(track.client, "transport.stop");
		track.played();
		return bytes;
	};
	// Channel 1's second point plays 100 again after channel 2's 20.
	CHECK(played(0, 4096) == Bytes{{0xB2, 11, 100}, {0xB2, 11, 20}, {0xB2, 11, 100}, {0xB2, 11, 40}});
	// Past the gap channel 2's 40 still stands: a locate there sends it, not channel 1's earlier 100.
	CHECK(played(3500, 64) == Bytes{{0xB2, 11, 40}});
	// A cycle jump back to frame 1500 sends channel 2's 20, whose point lies latest there.
	run(track.client, "transport.set", {{"left", 1500}, {"right", 2500}, {"cycle", true}});
	CHECK(played(2400, 256) == Bytes{{0xB2, 11, 100}, {0xB2, 11, 20}});
}

TEST_CASE("lanes of one controller side by side send a point that a gap follows, which a locate past it sends again",
	"[integration]")
{
	PatchTrack track;
	constexpr int64_t frame = 72; // ticks, about one at 48 kHz
	const Json trackId = run(track.client, "project.get").at("channels")[1].at("track");
	track.set({{"midiChannel", 2}});
	const auto lane = [&](int channel, const Json& points)
	{
		const Json added = run(track.client, "automationLane.add",
			{{"track", trackId}, {"target", {{"type", "controller"}, {"number", 11}, {"channel", channel}}}});
		run(track.client, "automationPoint.add", {{"lane", added.at("lane").at("id")}, {"points", points}});
	};
	const auto point = [](int64_t at, int value, bool terminator = false)
	{ return Json{{"position", at * frame}, {"shape", "step"}, {"value", value / 127.0}, {"terminator", terminator}}; };
	const auto played = [&track](int64_t from, int frames)
	{
		run(track.client, "transport.locate", {{"position", from}});
		track.played();
		run(track.client, "transport.play");
		const Bytes bytes = track.played(frames);
		run(track.client, "transport.stop");
		track.played();
		return bytes;
	};

	SECTION("a terminator that repeats its lane's value")
	{
		// Channel 2's terminator at frame 3000 repeats its 20 after channel 1's 100 at frame 2000.
		lane(0, {point(0, 100), point(2000, 100)});
		lane(1, {point(1000, 20), point(3000, 20, true)});
		CHECK(played(0, 4096) == Bytes{{0xB2, 11, 100}, {0xB2, 11, 20}, {0xB2, 11, 100}, {0xB2, 11, 20}});
		CHECK(played(3500, 64) == Bytes{{0xB2, 11, 20}});
	}
	SECTION("the lanes' last points in virgin territory")
	{
		run(track.client, "automation.set", {{"virginTerritory", true}});
		lane(0, {point(0, 100), point(2000, 100)});
		lane(1, Json::array({point(1000, 60)}));
		CHECK(played(0, 4096) == Bytes{{0xB2, 11, 100}, {0xB2, 11, 60}, {0xB2, 11, 100}});
		CHECK(played(2500, 64) == Bytes{{0xB2, 11, 100}});
	}
}
